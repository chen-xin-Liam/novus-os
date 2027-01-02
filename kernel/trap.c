/**
 * Novus OS - trap dispatch: exceptions, the timer, and syscalls (M4).
 *
 * One entry point for all three, because trap.S builds one frame for all
 * three. The return value is the frame to resume - normally the one the
 * trap came in on, but after a schedule it is another task's, which is
 * how the trap stub ends up iretq-ing into a different process.
 *
 * A fault raised in ring 3 kills that task and nothing else (README part
 * 9: a buggy program shows an error and the system keeps running). A
 * fault in ring 0 is a kernel bug; the stop report carries only the
 * exception class and error code before the machine halts.
 */

#include "kernel.h"
#include "idt.h"
#include <stddef.h>
#include "bsod.h"
#include "sched.h"
#include "rtc.h"
#include "lapic.h"
#include "vm.h"
#include "mm.h"
#include "msr.h"
#include "ipc.h"
#include "irq.h"
#include "serial.h"
#include "con.h"
#include "vga.h"
#include "../fs/novusfs/novusfs.h"
#include "../fs/vfs.h"
#include "../fs/vfs_mount.h"
#include "mountcfg.h"
#include "power.h"
#include "session.h"
#include "install.h"
#include "win32.h"
#include "wow32.h"
#include "pe32.h"
#include "pe.h"
#if CONFIG_NOVUS_DWM
#include "dwmsys.h"
#include "gfx3d.h"
#endif
#include "novu_format.h"
#include "novu_service.h"
#include "novu_index.h"
#include "novu_queue.h"
#include "novu_apply.h"
#include "net.h"
#include "net_http.h"
#include "svc.h"
#include "uid.h"
#include "perm.h"

/* The service operation numbers live in svc.h: the numbers did not change,
 * only the way an application reaches them. */
#include "panic.h"
#include "hwcap.h"
#include "ncgl_kernel.h"
#include "nvgpu_kernel.h"
#include "klog.h"
#include "klog_store.h"
#include "clock.h"
#include "signal.h"
#include "irqctx.h"
#include "workqueue.h"
#if CONFIG_NOVUS_SMEP_SMAP
#include "cpu.h"
#endif

/* FS_PATH_MAX and FS_IO_MAX are part of the svc ABI and live in svc.h. */
#define FS_FD_BASE 3u

typedef struct {
  UINT64 size;
  UINT16 mode;
  UINT8  pad[6];
} user_stat_t;

typedef struct {
  UINT32 ino;
  UINT16 mode;
  UINT16 name_len;
  char   name[NOVUSFS_NAME_MAX + 1u];
} user_dirent_t;

/* The clock readings the applications ask for. Both are fixed at 16
 * bytes so the structure never depends on the compiler's padding. */
typedef struct {
  INT64  sec;
  UINT32 nsec;
  UINT32 pad;
} user_timespec_t;

typedef struct {
  INT64 sec;
  INT64 usec;
} user_timeval_t;

_Static_assert(sizeof(user_stat_t) == FS_STAT_BYTES, "user stat ABI drift");
_Static_assert(sizeof(user_dirent_t) == FS_DIRENT_BYTES, "user dirent ABI drift");
_Static_assert(sizeof(user_timespec_t) == 16u, "user timespec ABI drift");
_Static_assert(sizeof(user_timeval_t) == 16u, "user timeval ABI drift");

static UINTN bounded_strlen(const char *s, UINTN cap) {
  UINTN n = 0;
  while (n < cap && s[n] != '\0') n++;
  return n;
}

/* x86_64 `syscall` is two bytes (0F 05). A blocking syscall parks its
 * task and rewinds RIP by this much so the call re-executes when a
 * message wakes it - no continuation state, just a replay. */
#define SYSCALL_INSN_LEN 2u

#define LAPIC_EOI 0xB0u

static const char *trap_name(UINT64 v) {
  static const char *names[32] = {
      "#DE divide error",     "#DB debug",          "NMI",
      "#BP breakpoint",       "#OF overflow",       "#BR bound range",
      "#UD invalid opcode",   "#NM device n/a",     "#DF double fault",
      "coprocessor",          "#TS invalid TSS",    "#NP segment",
      "#SS stack",            "#GP general protection", "#PF page fault",
      "reserved",             "#MF x87",            "#AC alignment",
      "#MC machine check",    "#XM SIMD",           "#VE virtualization",
      "#CP control protection", "#23",              "#24",
      "#25",                  "#26",                "#27",
      "#28",                  "#HV",                "#VC",
      "#SX",                  "#31"};

  return (v < 32u) ? names[v] : "unknown";
}

/* Read one byte of user memory through the task's own tables. The kernel
 * runs on the kernel CR3 while a syscall is handled, so it cannot simply
 * dereference the pointer - and it must not: a user pointer can be
 * unmapped or point at kernel memory. */
static int user_read_byte(UINT64 cr3, UINT64 va, UINT8 *out) {
  vm_space_t sp;
  UINT64     phys;

  /* Borrowed view of the task's space: nothing here allocates or frees, so
   * the accounting fields stay empty. */
  memset(&sp, 0, sizeof(sp));
  sp.pml4_phys = cr3 & ~0xFFFULL;
  if (va > 0x00007FFFFFFFFFFFULL || !vm_user_access(&sp, va, 0)) {
    return -1;
  }
  phys = vm_translate(&sp, va);
  if (phys == 0) {
    return -1;
  }
#if CONFIG_NOVUS_SMEP_SMAP
  if (vm_smap_copy_active(cr3, va, out, 1u, 0)) return 0;
#endif
  *out = *(const UINT8 *)phys_to_virt(phys);
  return 0;
}

/* User output is not a trusted kernel record. Keep it off both log rings. */
static void sys_write_serial(const char *buf) {
  UINT64 flags = irq_save();

  serial_puts("[USER] ");
  serial_puts(buf);
  serial_puts("\n");
  irq_restore(flags);
}

static void sys_write(trap_frame_t *f) {
  UINT64 cr3 = (sched_current() != 0) ? sched_current()->cr3 : 0;
  UINT64 len = f->rdx;
  UINT64 i;
  char   buf[129];

  if (len > 128u) {
    len = 128u;
  }
  if (cr3 == 0) {
    f->rax = (UINT64)-1;
    return;
  }
  for (i = 0; i < len; i++) {
    UINT8 b;

    if (user_read_byte(cr3, f->rsi + i, &b) != 0) {
      buf[i] = '\0';
      sys_write_serial(buf);
      f->rax = (UINT64)-1;
      return;
    }
    buf[i] = (char)b;
  }
  buf[len] = '\0';
  sys_write_serial(buf);
  f->rax = len;
}

/* Copy `len` bytes between user memory and the kernel buffer, following
 * the task's page table a page at a time. Returns 0, or -1 as soon as a
 * page is not mapped - a bad pointer must fail the syscall, not fault the
 * kernel. */
int user_copy(UINT64 cr3, UINT64 va, void *buf, UINT64 len, int to_user) {
  UINT8 *p = (UINT8 *)buf;
  UINT64 done = 0;

  if (cr3 == 0 || (len != 0 && buf == 0) ||
      (len != 0 && (va > 0x00007FFFFFFFFFFFULL ||
                    len - 1u > 0x00007FFFFFFFFFFFULL - va))) {
    return -1;
  }
  while (done < len) {
    UINT64 page = (va + done) & ~0xFFFULL;
    UINT64 off = (va + done) & 0xFFFULL;
    UINT64 chunk = 4096u - off;
    vm_space_t sp;
    UINT64 phys;
    UINT8 *k;

    if (chunk > len - done) {
      chunk = len - done;
    }
    memset(&sp, 0, sizeof(sp));
    sp.pml4_phys = cr3 & ~0xFFFULL;
    if (!vm_user_access(&sp, va + done, to_user)) {
      return -1;
    }
    phys = vm_translate(&sp, page);
    if (phys == 0) {
      return -1;
    }
#if CONFIG_NOVUS_SMEP_SMAP
    if (vm_smap_copy_active(cr3, va + done, p + done, chunk, to_user)) {
      done += chunk;
      continue;
    }
#endif
    k = (UINT8 *)phys_to_virt(phys + off);
    if (to_user) {
      memcpy(k, p + done, chunk);
    } else {
      memcpy(p + done, k, chunk);
    }
    done += chunk;
  }
  return 0;
}

/* A path is a UTF-8 string. Rejecting malformed input here keeps invalid
 * byte sequences out of the VFS, where they would become file names that
 * no application can round-trip or display. */
static int utf8_path_ok(const char *s, UINTN n) {
  UINTN i = 0;

  while (i < n) {
    UINT8  b = (UINT8)s[i];
    UINT32 cp;
    UINT32 extra;
    UINT32 min;
    UINTN  k;

    if (b < 0x80u) {
      i++;
      continue;
    }
    if ((b & 0xE0u) == 0xC0u) {
      cp = (UINT32)(b & 0x1Fu);
      extra = 1u;
      min = 0x80u;
    } else if ((b & 0xF0u) == 0xE0u) {
      cp = (UINT32)(b & 0x0Fu);
      extra = 2u;
      min = 0x800u;
    } else if ((b & 0xF8u) == 0xF0u) {
      cp = (UINT32)(b & 0x07u);
      extra = 3u;
      min = 0x10000u;
    } else {
      return 0;
    }
    if (i + extra >= n) {
      return 0;
    }
    for (k = 1; k <= extra; k++) {
      if (((UINT8)s[i + k] & 0xC0u) != 0x80u) {
        return 0;
      }
      cp = (cp << 6) | (UINT32)((UINT8)s[i + k] & 0x3Fu);
    }
    if (cp < min || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
      return 0;
    }
    i += extra + 1u;
  }
  return 1;
}

static int user_path(task_t *t, UINT64 va, char path[FS_PATH_MAX]) {
  UINTN i;
  memset(path, 0, FS_PATH_MAX);
  for (i = 0; i < FS_PATH_MAX; i++) {
    if (user_copy(t->cr3, va + i, &path[i], 1u, 0) != 0) {
      return SVC_EFAULT;
    }
    if (path[i] == '\0') {
      if (i == 0) {
        return SVC_ENOENT;
      }
      return utf8_path_ok(path, i) ? 0 : SVC_EINVAL;
    }
  }
  return SVC_ENAMETOOLONG;
}

static int fs_fd_index(task_t *t, UINT64 fd) {
  UINT64 index;
  /* Filesystem handles are task-local slots, not global kernel objects:
   * subtracting the public base selects only the current task's table.
   * Reusing another task's numeric descriptor therefore cannot grant access. */
  if (fd < FS_FD_BASE) return -1;
  index = fd - FS_FD_BASE;
  if (index >= TASK_FD_MAX || !TASK_FD(t)->fd[index].used) return -1;
  return (int)index;
}

/* The back end a descriptor was opened on. A NULL means a descriptor from
 * before mount points existed; those all belonged to the boot root. */
static vfs_fs_t *fd_fs(task_t *t, int index) {
  return (TASK_FD(t)->fd[index].fs != NULL) ? TASK_FD(t)->fd[index].fs : vfs_root();
}

/* A filesystem call from a task that has no session is refused with
 * FS_EDENIED instead of -1: -1 means "no such file", and a shell that
 * cannot tell the two apart tells the user the disk is empty when it is
 * only locked. */
#define FS_EDENIED (-2)
/* -3: the two paths are on different file systems. Neither is at fault; the
 * move is possible, it just needs a copy and a delete, which the caller (the
 * shell's `mv`) does. Reported as a distinct code because the release
 * checklist asks cross-partition rename for EXDEV. */
#define FS_EXDEV SVC_EXDEV
/* -4: same file system, but this back end has no rename operation or the mount
 * is read-only. NovusFS, NTFS and ext4 all implement one; a back end without it
 * (FAT, ISO9660, exFAT) still gets a working move because the shell emulates it
 * with a copy and a delete, and a read-only mount fails at create time with its
 * own message. */
#define FS_ENOTSUP SVC_ENOTSUP

static UINT64 fs_fail(task_t *t) {
  return (t == NULL || !session_logged_in()) ? (UINT64)FS_EDENIED : (UINT64)-1;
}

#define FS_O_CREAT  0x040u
#define FS_O_EXCL   0x080u
#define FS_O_TRUNC  0x200u
#define FS_O_APPEND 0x400u
#define FS_O_NONBLOCK 0x800u
#define FS_AT_FDCWD ((UINT64)(INT64)-100)
#define FS_ACCESS_RDONLY 1u
#define FS_ACCESS_WRONLY 2u
#define FS_OFFSET_MAX 0x7fffffffffffffffULL

static int fs_free_slot(task_t *t) {
  for (UINT32 i = 0; i < TASK_FD_MAX; i++) {
    if (!TASK_FD(t)->fd[i].used) return (int)i;
  }
  return SVC_EMFILE;
}

static INT64 fs_install_fd(task_t *t, int slot, vfs_fs_t *fs, UINT32 ino,
                          UINT8 is_dir, UINT8 access, UINT16 status) {
  for (UINT32 d = 0; d < TASK_FD_MAX; d++) {
    if (TASK_FD(t)->fd_state[d].refs != 0u) continue;
    memset(&TASK_FD(t)->fd_state[d], 0, sizeof(TASK_FD(t)->fd_state[d]));
    TASK_FD(t)->fd_state[d].refs = 1u;
    TASK_FD(t)->fd_state[d].status = status;
    memset(&TASK_FD(t)->fd[slot], 0, sizeof(TASK_FD(t)->fd[slot]));
    TASK_FD(t)->fd[slot].ino = ino;
    TASK_FD(t)->fd[slot].fs = fs;
    TASK_FD(t)->fd[slot].used = 1;
    TASK_FD(t)->fd[slot].is_dir = is_dir;
    TASK_FD(t)->fd[slot].access = access;
    TASK_FD(t)->fd[slot].description = (UINT8)d;
    return FS_FD_BASE + slot;
  }
  return SVC_EMFILE;
}

static void fs_clear_fd(task_t *t, int slot) {
  UINT8 d = TASK_FD(t)->fd[slot].description;
  if (--TASK_FD(t)->fd_state[d].refs == 0u) memset(&TASK_FD(t)->fd_state[d], 0, sizeof(TASK_FD(t)->fd_state[d]));
  memset(&TASK_FD(t)->fd[slot], 0, sizeof(TASK_FD(t)->fd[slot]));
}

/* A relative directory fd binds to an inode, not its mutable name. Without
 * mount ancestry, refuse '..' instead of silently selecting a wrong mount. */
static int fs_relative_leaf(vfs_fs_t *fs, UINT32 *dir, char *path, char **leaf) {
  char *p = path;
  UINT16 mode;
  for (;;) {
    char *start = p;
    char *end;
    UINTN n;

    while (*p && *p != '/') p++;
    end = p;
    while (*p == '/') p++;
    n = (UINTN)(end - start);
    if (n > VFS_NAME_MAX) return SVC_ENAMETOOLONG;
    *end = 0;
    if (n == 2u && start[0] == '.' && start[1] == '.') return SVC_ENOTSUP;
    if (*p == 0) {
      *leaf = start;
      return 0;
    }
    if (n == 1u && start[0] == '.') continue;
    *dir = fs->lookup(fs, *dir, start);
    if (*dir == 0u) return SVC_ENOENT;
    if (fs->stat(fs, *dir, NULL, &mode) != 0) return SVC_EIO;
    if (mode != VFS_MODE_DIR) return SVC_ENOTDIR;
  }
}

static INT64 fs_open_path(task_t *t, UINT64 dirfd, char *path, UINT64 flags,
                          UINT8 access) {
  vfs_fs_t *fs = NULL;
  UINT32 ino = 0, parent = 0;
  UINT16 mode;
  char *leaf = NULL;
  const UINTN len = bounded_strlen(path, FS_PATH_MAX);
  const int trailing_slash = len != 0u && path[len - 1u] == '/';
  int slot = fs_free_slot(t);

  if (slot < 0) return slot;
  if (len == 0u) return SVC_ENOENT;
  if (path[0] == '/' || dirfd == FS_AT_FDCWD) {
    ino = vfs_resolve_path(path, &fs);
    if (ino == 0u && (flags & FS_O_CREAT) != 0u && !trailing_slash &&
        vfs_resolve_parent(path, &fs, &parent, &leaf) != 0) return SVC_ENOENT;
  } else {
    int d = fs_fd_index(t, dirfd);
    int rc;
    if (d < 0) return SVC_EBADF;
    if (!TASK_FD(t)->fd[d].is_dir) return SVC_ENOTDIR;
    fs = fd_fs(t, d);
    if (fs == NULL) return SVC_EBADF;
    parent = TASK_FD(t)->fd[d].ino;
    rc = fs_relative_leaf(fs, &parent, path, &leaf);
    if (rc != 0) return rc;
    ino = (leaf[0] == '.' && leaf[1] == 0) ? parent : fs->lookup(fs, parent, leaf);
    if (trailing_slash && ino == 0u) leaf = NULL;
  }
  if (ino == 0u) {
    if (leaf == NULL || (flags & FS_O_CREAT) == 0u) return SVC_ENOENT;
    if (vfs_name_is_dot(leaf)) return SVC_EINVAL;
    if (fs->stat(fs, parent, NULL, &mode) != 0) return SVC_EIO;
    if (mode != VFS_MODE_DIR) return SVC_ENOTDIR;
    if (fs->readonly) return SVC_EROFS;
    if (fs->creat == NULL) return SVC_ENOTSUP;
    ino = fs->creat(fs, parent, leaf);
    if (ino == 0u) return SVC_EIO;
  } else {
    if ((flags & (FS_O_CREAT | FS_O_EXCL)) == (FS_O_CREAT | FS_O_EXCL)) return SVC_EEXIST;
    if (fs->stat(fs, ino, NULL, &mode) != 0) return SVC_EIO;
    if (mode != VFS_MODE_FILE) return SVC_EISDIR;
    if (trailing_slash) return SVC_ENOTDIR;
    if (access != FS_ACCESS_RDONLY && fs->readonly &&
        (access != 0u || (flags & FS_O_TRUNC) != 0u)) return SVC_EROFS;
    if ((flags & FS_O_TRUNC) != 0u) {
      if (fs->trunc == NULL) return SVC_ENOTSUP;
      if (fs->trunc(fs, ino) != 0) return SVC_EIO;
    }
  }
  return fs_install_fd(t, slot, fs, ino, 0u, access, (UINT16)(flags & (FS_O_APPEND | FS_O_NONBLOCK)));
}

static void sys_fs_open(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  UINT64 flags = (f->rsi & 1u ? FS_O_CREAT : 0u) | (f->rsi & FS_O_TRUNC);
  int rc;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((t->sandbox_flags & SANDBOX_DENY_WRITE) != 0u &&
      ((f->rsi & 1u) != 0u || (f->rsi & FS_O_TRUNC) != 0u)) {
    f->rax = SVC_EACCES;
    return;
  }
  if ((f->rsi & ~(1ULL | FS_O_TRUNC)) != 0u) { f->rax = SVC_EINVAL; return; }
  rc = user_path(t, f->rdi, path);
  f->rax = rc != 0 ? (INT64)rc : fs_open_path(t, FS_AT_FDCWD, path, flags, 0u);
}

static void sys_fs_openat(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  UINT64 len = f->r10, flags = f->rdx, mode = flags & 3u;
  UINT8 access = mode == 0u ? FS_ACCESS_RDONLY : mode == 1u ? FS_ACCESS_WRONLY : 0u;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((t->sandbox_flags & SANDBOX_DENY_WRITE) != 0u &&
      (access != FS_ACCESS_RDONLY ||
       (flags & (FS_O_CREAT | FS_O_TRUNC)) != 0u)) {
    f->rax = SVC_EACCES;
    return;
  }
  if (len < 2u || len > sizeof(path) || mode == 3u ||
      (flags & ~(3ULL | FS_O_CREAT | FS_O_EXCL | FS_O_TRUNC | FS_O_APPEND | FS_O_NONBLOCK)) != 0u ||
      ((flags & FS_O_EXCL) != 0u && (flags & FS_O_CREAT) == 0u) ||
      ((flags & FS_O_TRUNC) != 0u && access == FS_ACCESS_RDONLY)) {
    f->rax = SVC_EINVAL;
    return;
  }
  if (user_copy(t->cr3, f->rsi, path, len, 0) != 0) { f->rax = SVC_EFAULT; return; }
  if (bounded_strlen(path, (UINTN)len) != len - 1u || !utf8_path_ok(path, len - 1u)) {
    f->rax = SVC_EINVAL;
    return;
  }
  f->rax = fs_open_path(t, f->rdi, path, flags, access);
}

typedef struct { UINT64 base, len; } fs_iovec_t;
_Static_assert(sizeof(fs_iovec_t) == 16u, "iovec ABI drift");

static int fs_user_page(UINT64 va, int writable, void *arg) {
  return vm_user_access(arg, va, writable) ? 0 : -1;
}

static INT64 fs_do_io(trap_frame_t *f, int write, int positioned, int vector) {
  task_t *t = sched_current();
  fs_iovec_t spans[FS_IOV_MAX];
  UINT8 buf[FS_IO_MAX];
  vfs_fs_t *fs;
  UINT64 off, count, total = 0, done = 0;
  INT64 n;
  int slot;
  UINT8 description;
  vm_space_t space = {0};

  if (t == NULL || !session_logged_in()) return SVC_EACCES;
  if (write && (t->sandbox_flags & SANDBOX_DENY_WRITE) != 0u) return SVC_EACCES;
  slot = fs_fd_index(t, f->rdi);
  if (slot < 0 || (write ? TASK_FD(t)->fd[slot].access == FS_ACCESS_RDONLY
                         : TASK_FD(t)->fd[slot].access == FS_ACCESS_WRONLY)) return SVC_EBADF;
  if (TASK_FD(t)->fd[slot].is_dir) return SVC_EISDIR;
  description = TASK_FD(t)->fd[slot].description;
  off = positioned ? f->r10 : TASK_FD(t)->fd_state[description].offset;
  if (off > FS_OFFSET_MAX) return SVC_EINVAL;
  if (vector) {
    count = f->rdx;
    if (count > FS_IOV_MAX) return SVC_EINVAL;
    if (user_copy(t->cr3, f->rsi, spans, count * sizeof(spans[0]), 0) != 0) return SVC_EFAULT;
  } else {
    count = 1;
    spans[0] = (fs_iovec_t){f->rsi, f->rdx};
  }
  space.pml4_phys = t->cr3 & ~0xfffULL;
  for (UINT64 i = 0; i < count; i++) {
    UINT64 len = spans[i].len;
    if (len > FS_IO_MAX - total) len = FS_IO_MAX - total;
    spans[i].len = len;
    if (!svc_ptr_ok(spans[i].base, len, !write, fs_user_page, &space)) return SVC_EFAULT;
    if (write && user_copy(t->cr3, spans[i].base, buf + total, len, 0) != 0) return SVC_EFAULT;
    total += len;
  }
  if (total == 0u) return 0;
  fs = fd_fs(t, slot);
  if (fs == NULL) return SVC_EBADF;
  if (write) {
    if (fs->readonly) return SVC_EROFS;
    if (fs->write == NULL) return SVC_ENOTSUP;
    if (!positioned && (TASK_FD(t)->fd_state[description].status & FS_O_APPEND) != 0u && fs->stat(fs, TASK_FD(t)->fd[slot].ino, &off, NULL) != 0)
      return SVC_EIO;
    if (off > FS_OFFSET_MAX || total > FS_OFFSET_MAX - off) return SVC_EFBIG;
    n = fs->write(fs, TASK_FD(t)->fd[slot].ino, off, buf, (UINT32)total);
  } else {
    if (fs->read == NULL) return SVC_ENOTSUP;
    n = fs->read(fs, TASK_FD(t)->fd[slot].ino, off, buf, (UINT32)total);
  }
  if (n < 0) return n == SVC_EGENERIC ? SVC_EIO : n;
  if ((UINT64)n > total || (UINT64)n > FS_OFFSET_MAX - off) return SVC_EIO;
  if (!write) {
    for (UINT64 i = 0; i < count && done < (UINT64)n; i++) {
      UINT64 len = (UINT64)n - done;
      if (len > spans[i].len) len = spans[i].len;
      if (user_copy(t->cr3, spans[i].base, buf + done, len, 1) != 0) return SVC_EFAULT;
      done += len;
    }
  }
  if (!positioned && n > 0) TASK_FD(t)->fd_state[description].offset = off + (UINT64)n;
  t->disk_bytes += (UINT64)n;
  return n;
}

static void sys_fs_read(trap_frame_t *f)   { f->rax = fs_do_io(f, 0, 0, 0); }
static void sys_fs_write(trap_frame_t *f)  { f->rax = fs_do_io(f, 1, 0, 0); }
static void sys_fs_pread(trap_frame_t *f)  { f->rax = fs_do_io(f, 0, 1, 0); }
static void sys_fs_pwrite(trap_frame_t *f) { f->rax = fs_do_io(f, 1, 1, 0); }
static void sys_fs_readv(trap_frame_t *f)  { f->rax = fs_do_io(f, 0, 0, 1); }
static void sys_fs_writev(trap_frame_t *f) { f->rax = fs_do_io(f, 1, 0, 1); }

static void sys_fs_lseek(trap_frame_t *f) {
  task_t *t = sched_current();
  vfs_fs_t *fs;
  UINT64 base, size, pos, delta = f->rsi;
  UINT16 mode;
  int index;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((index = fs_fd_index(t, f->rdi)) < 0) { f->rax = SVC_EBADF; return; }
  if (TASK_FD(t)->fd[index].is_dir) { f->rax = SVC_ESPIPE; return; }
  f->rax = SVC_EINVAL;
  if (f->rdx > 2u) return;
  fs = fd_fs(t, index);
  if (fs == NULL || fs->stat(fs, TASK_FD(t)->fd[index].ino, &size, &mode) != 0) {
    f->rax = SVC_EIO;
    return;
  }
  if (mode != VFS_MODE_FILE) { f->rax = SVC_ESPIPE; return; }
  base = f->rdx == 0u ? 0u : (f->rdx == 1u ? TASK_FD(t)->fd_state[TASK_FD(t)->fd[index].description].offset : size);
  if ((delta >> 63) != 0u) {
    UINT64 magnitude = 0u - delta;
    if (magnitude > base) return;
    pos = base - magnitude;
  } else {
    if (base > FS_OFFSET_MAX || delta > FS_OFFSET_MAX - base) { f->rax = SVC_EOVERFLOW; return; }
    pos = base + delta;
  }
  if (pos > FS_OFFSET_MAX) { f->rax = SVC_EOVERFLOW; return; }
  TASK_FD(t)->fd_state[TASK_FD(t)->fd[index].description].offset = pos;
  f->rax = pos;
}

static void sys_fs_close(trap_frame_t *f) {
  task_t *t = sched_current();
  int slot = t == NULL ? -1 : fs_fd_index(t, f->rdi);
  if (slot < 0) { f->rax = SVC_EBADF; return; }
  fs_clear_fd(t, slot);
  f->rax = 0;
}

static INT64 fs_dup_into(task_t *t, int src, int dst) {
  if (src != dst) {
    if (TASK_FD(t)->fd[dst].used) fs_clear_fd(t, dst);
    TASK_FD(t)->fd[dst] = TASK_FD(t)->fd[src];
    TASK_FD(t)->fd_state[TASK_FD(t)->fd[src].description].refs++;
  }
  return FS_FD_BASE + dst;
}

static INT64 fs_dup_min(task_t *t, int src, UINT64 minimum) {
  if (minimum >= FS_FD_BASE + TASK_FD_MAX) return SVC_EINVAL;
  if (minimum < FS_FD_BASE) minimum = FS_FD_BASE;
  for (UINT64 fd = minimum; fd < FS_FD_BASE + TASK_FD_MAX; fd++) {
    if (!TASK_FD(t)->fd[fd - FS_FD_BASE].used) return fs_dup_into(t, src, (int)(fd - FS_FD_BASE));
  }
  return SVC_EMFILE;
}

static void sys_fs_dup(trap_frame_t *f) {
  task_t *t = sched_current();
  int src = t == NULL ? -1 : fs_fd_index(t, f->rdi);
  f->rax = src < 0 ? SVC_EBADF : fs_dup_min(t, src, FS_FD_BASE);
}

static void sys_fs_dup2(trap_frame_t *f) {
  task_t *t = sched_current();
  int src = t == NULL ? -1 : fs_fd_index(t, f->rdi);
  f->rax = src < 0 || f->rsi < FS_FD_BASE || f->rsi >= FS_FD_BASE + TASK_FD_MAX
             ? SVC_EBADF : fs_dup_into(t, src, (int)(f->rsi - FS_FD_BASE));
}

static void sys_fs_fcntl(trap_frame_t *f) {
  task_t *t = sched_current();
  int src = t == NULL ? -1 : fs_fd_index(t, f->rdi);
  UINT8 d;
  if (src < 0) { f->rax = SVC_EBADF; return; }
  d = TASK_FD(t)->fd[src].description;
  switch (f->rsi) {
  case 0u: f->rax = fs_dup_min(t, src, f->rdx); return;
  case 3u:
    f->rax = TASK_FD(t)->fd_state[d].status | (TASK_FD(t)->fd[src].is_dir || TASK_FD(t)->fd[src].access == FS_ACCESS_RDONLY
                                    ? 0u : TASK_FD(t)->fd[src].access == FS_ACCESS_WRONLY ? 1u : 2u);
    return;
  case 4u:
    if ((f->rdx & ~(3ULL | FS_O_APPEND | FS_O_NONBLOCK)) != 0u) break;
    TASK_FD(t)->fd_state[d].status = (UINT16)(f->rdx & (FS_O_APPEND | FS_O_NONBLOCK));
    f->rax = 0;
    return;
  }
  f->rax = SVC_EINVAL;
}

static void sys_fs_stat(trap_frame_t *f) {
  task_t *t = sched_current();
  vfs_fs_t *fs = NULL;
  char path[FS_PATH_MAX];
  user_stat_t out;
  UINT32 ino;
  UINT64 size;
  UINT16 mode;
  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, path) != 0 ||
      (ino = vfs_resolve_path(path, &fs)) == 0 || fs == NULL ||
      fs->stat(fs, ino, &size, &mode) != 0) { f->rax = fs_fail(t); return; }
  memset(&out, 0, sizeof(out));
  out.size = size;
  out.mode = mode;
  f->rax = user_copy(t->cr3, f->rsi, &out, sizeof(out), 1) == 0 ? 0 : (UINT64)-1;
}

/* Total and free bytes of the volume that holds `rdi`. `rsi` points at a
 * user_space_t; nothing is written unless the back end answered, so a failed
 * call cannot hand the caller two zeros that read as an empty but healthy
 * disk. */
static void sys_fs_statfs(trap_frame_t *f) {
  task_t       *t = sched_current();
  char          path[FS_PATH_MAX];
  user_space_t  out;
  const char   *kind = NULL;
  UINTN         n = 0;

  memset(&out, 0, sizeof(out));
  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, path) != 0 ||
      vfs_space_path(path, &out.total_bytes, &out.free_bytes, &kind) != 0) {
    f->rax = fs_fail(t);
    return;
  }
  if (kind != NULL) {
    /* One byte short of the field: the copy must stay NUL-terminated even if
     * a back end name ever grows. */
    while (kind[n] != '\0' && n + 1u < sizeof(out.fstype)) {
      out.fstype[n] = kind[n];
      n++;
    }
  }
  f->rax = user_copy(t->cr3, f->rsi, &out, sizeof(out), 1) == 0
               ? 0
               : (UINT64)-1;
}

static void sys_fs_opendir(trap_frame_t *f) {
  task_t *t = sched_current();
  vfs_fs_t *fs = NULL;
  char path[FS_PATH_MAX];
  UINT32 ino;
  UINT16 mode;
  int slot, rc;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  rc = user_path(t, f->rdi, path);
  if (rc != 0) { f->rax = (INT64)rc; return; }
  slot = fs_free_slot(t);
  if (slot < 0) { f->rax = (INT64)slot; return; }
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == NULL) { f->rax = SVC_ENOENT; return; }
  if (fs->stat(fs, ino, NULL, &mode) != 0) { f->rax = SVC_EIO; return; }
  if (mode != VFS_MODE_DIR) { f->rax = SVC_ENOTDIR; return; }
  f->rax = fs_install_fd(t, slot, fs, ino, 1u, 0u, 0u);
}

typedef struct { UINT32 skip; UINT32 seen; user_dirent_t *entry; vfs_fs_t *fs; } readdir_ctx_t;
static void fs_readdir_pick(void *arg, UINT32 ino, const char *name) {
  readdir_ctx_t *ctx = (readdir_ctx_t *)arg;
  if (ctx->seen++ != ctx->skip) return;
  ctx->entry->ino = ino;
  ctx->entry->name_len = (UINT16)bounded_strlen(name, NOVUSFS_NAME_MAX);
  memcpy(ctx->entry->name, name, ctx->entry->name_len + 1u);
  (void)ctx->fs->stat(ctx->fs, ino, NULL, &ctx->entry->mode);
}

static void sys_fs_readdir(trap_frame_t *f) {
  task_t *t = sched_current();
  vfs_fs_t *fs;
  user_dirent_t out;
  readdir_ctx_t ctx;
  int index;
  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((index = fs_fd_index(t, f->rdi)) < 0) { f->rax = SVC_EBADF; return; }
  if (!TASK_FD(t)->fd[index].is_dir) { f->rax = SVC_ENOTDIR; return; }
  if (f->rdx != 0u && f->rdx < sizeof(out)) { f->rax = SVC_ERANGE; return; }
  fs = fd_fs(t, index);
  if (fs == NULL) { f->rax = SVC_EIO; return; }
  memset(&out, 0, sizeof(out));
  ctx.skip = TASK_FD(t)->fd_state[TASK_FD(t)->fd[index].description].dir_index;
  ctx.seen = 0;
  ctx.entry = &out;
  ctx.fs = fs;
  if (fs->readdir(fs, TASK_FD(t)->fd[index].ino, fs_readdir_pick, &ctx) != 0) { f->rax = SVC_EIO; return; }
  if (ctx.seen <= ctx.skip) { f->rax = 0; return; }
  if (user_copy(t->cr3, f->rsi, &out, sizeof(out), 1) != 0) { f->rax = SVC_EFAULT; return; }
  TASK_FD(t)->fd_state[TASK_FD(t)->fd[index].description].dir_index++;
  f->rax = 1;
}

static void sys_fs_mkdir(trap_frame_t *f) {
  task_t *t = sched_current();
  vfs_fs_t *fs = NULL;
  char path[FS_PATH_MAX];
  UINT32 parent;
  UINT32 existing;
  char *leaf;
  if (t == NULL || !session_logged_in()) { f->rax = (UINT64)FS_EDENIED; return; }
  if (user_path(t, f->rdi, path) != 0 ||
      vfs_resolve_parent(path, &fs, &parent, &leaf) != 0 || fs == NULL) {
    f->rax = fs_fail(t);
    return;
  }
  /* 拒绝的原因是可区分的，就按原因回码。整条链路以前把「名字被占用」和
   * 「卷是只读的」都压成 -1，用户态只能写一句「操作失败：名称已存在或
   * 文件系统不支持」，让人自己去猜是哪一种；猜错的代价是反复重试一件
   * 永远不会成功的事（往只读盘里新建），或者去怀疑磁盘坏了（只是名字
   * 重了）。MKDIR 的两条拒绝路径原因都已经确定，所以在这里分开报，
   * 其余（路径非法、后端自己失败且没带 errno）继续走 -1。 */
  if (fs->readonly != 0u) { f->rax = (UINT64)(INT64)SVC_EROFS; return; }
  existing = fs->lookup(fs, parent, leaf);
  if (existing != 0) { f->rax = (UINT64)(INT64)SVC_EEXIST; return; }
  f->rax = fs->mkdir(fs, parent, leaf) == 0 ? (UINT64)-1 : 0;
}

/* Remove a file or an empty directory by path. Refuses a non-empty
 * directory, a mount point itself and any write to a read-only volume. */
static void sys_fs_unlink(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32 ino;
  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, path) != 0) {
    f->rax = fs_fail(t);
    return;
  }
  ino = vfs_resolve_path(path, &fs);
  if (ino != 0u && sched_fs_busy(fs, ino)) {
    f->rax = (UINT64)(INT64)SVC_EBUSY;
    return;
  }
  {
    /* 删除的拒绝原因在挂载层已经分开（找不到 / 不是目录 / 目录非空 /
     * 只读卷 / 系统树 / 正被占用 / 后端不支持 / 设备错），这里照原样回给
     * 用户态。以前统一折成 fs_fail() 的 -1，文件管理器只能写一句
     * 「删除失败：目录非空或文件系统不支持」，用户分不清该去清空目录、
     * 换个卷，还是这台机器根本不让删。 */
    INT64 rc = (INT64)vfs_mount_unlink_code(path);
    f->rax = (UINT64)rc;
  }
}

static void sys_fs_rmdir(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32 ino;
  int rc;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  rc = user_path(t, f->rdi, path);
  if (rc != 0) { f->rax = (INT64)rc; return; }
  ino = vfs_resolve_path(path, &fs);
  if (ino != 0u && sched_fs_busy(fs, ino)) { f->rax = SVC_EBUSY; return; }
  f->rax = (INT64)vfs_mount_rmdir_path(path);
}

static INT64 fs_resize(vfs_fs_t *fs, UINT32 ino, UINT64 size) {
  UINT16 mode;
  if (fs == NULL) return SVC_EBADF;
  if (fs->readonly) return SVC_EROFS;
  if (fs->stat(fs, ino, NULL, &mode) != 0) return SVC_EIO;
  if (mode != VFS_MODE_FILE) return SVC_EISDIR;
  if (fs->kind == VFS_KIND_NOVUSFS) return novusfs_resize(fs->ctx, ino, size);
  if (size == 0u && fs->trunc != NULL) return fs->trunc(fs, ino) == 0 ? 0 : SVC_EIO;
  return SVC_ENOTSUP;
}

static void sys_fs_truncate(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32 ino;
  int rc;

  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  rc = user_path(t, f->rdi, path);
  if (rc != 0) { f->rax = (INT64)rc; return; }
  ino = vfs_resolve_path(path, &fs);
  f->rax = ino == 0u ? SVC_ENOENT : fs_resize(fs, ino, f->rsi);
}

static void sys_fs_ftruncate(trap_frame_t *f) {
  task_t *t = sched_current();
  int slot;
  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  slot = fs_fd_index(t, f->rdi);
  if (slot < 0 || TASK_FD(t)->fd[slot].access == FS_ACCESS_RDONLY) { f->rax = SVC_EBADF; return; }
  f->rax = fs_resize(fd_fs(t, slot), TASK_FD(t)->fd[slot].ino, f->rsi);
}

static void sys_fs_sync(trap_frame_t *f) {
  task_t *t = sched_current();
  int slot;
  vfs_fs_t *fs;
  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((slot = fs_fd_index(t, f->rdi)) < 0) { f->rax = SVC_EBADF; return; }
  if (f->rsi > 1u) { f->rax = SVC_EINVAL; return; }
  fs = fd_fs(t, slot);
  if (fs == NULL || fs->sync == NULL) { f->rax = SVC_ENOTSUP; return; }
  f->rax = fs->sync(fs) == 0 ? 0 : SVC_EIO;
}

static void sys_fs_ioctl(trap_frame_t *f) {
  task_t *t = sched_current();
  f->rax = t == NULL || fs_fd_index(t, f->rdi) < 0 ? SVC_EBADF : SVC_ENOTTY;
}

static void sys_hwcap(trap_frame_t *f) {
  char buf[HWCAP_SNAPSHOT_CAP];
  UINT32 n;

  if (f->rdi == 0u || f->rsi == 0u || f->rsi > sizeof(buf)) {
    f->rax = (UINT64)SVC_EINVAL;
    return;
  }
  n = hwcap_snapshot(buf, (UINT32)f->rsi);
  f->rax = user_copy(sched_current()->cr3, f->rdi, buf, n + 1u, 1) == 0
               ? (UINT64)n
               : (UINT64)SVC_EFAULT;
}

static void sys_fs_fstat(trap_frame_t *f) {
  task_t *t = sched_current();
  user_stat_t out = {0};
  vfs_fs_t *fs;
  int slot;
  if (t == NULL || !session_logged_in()) { f->rax = SVC_EACCES; return; }
  if ((slot = fs_fd_index(t, f->rdi)) < 0) { f->rax = SVC_EBADF; return; }
  fs = fd_fs(t, slot);
  if (fs == NULL || fs->stat(fs, TASK_FD(t)->fd[slot].ino, &out.size, &out.mode) != 0) {
    f->rax = SVC_EIO;
    return;
  }
  f->rax = user_copy(t->cr3, f->rsi, &out, sizeof(out), 1) == 0 ? 0 : SVC_EFAULT;
}

static void sys_fs_link(trap_frame_t *f) {
  task_t *t = sched_current();
  char from[FS_PATH_MAX], to[FS_PATH_MAX];
  int rc;
  f->rax = fs_fail(t);
  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, from) != 0 ||
      user_path(t, f->rsi, to) != 0) return;
  rc = vfs_mount_link_path(from, to);
  if (rc == VFS_RENAME_EXDEV) rc = FS_EXDEV;
  if (rc == VFS_RENAME_NOSYS) rc = FS_ENOTSUP;
  f->rax = (UINT64)(INT64)rc;
}

/* Rename (move) a path. Inode numbers are only meaningful inside one back
 * end, so the two paths must resolve to the same mount; when they do not the
 * answer is FS_EXDEV rather than a flat failure, because the operation is
 * still possible through copy + delete and the shell needs to know that. */
static void sys_fs_rename(trap_frame_t *f) {
  task_t *t = sched_current();
  char from[FS_PATH_MAX];
  char to[FS_PATH_MAX];
  int rc;

  if (t == NULL || !session_logged_in() ||
      user_path(t, f->rdi, from) != 0 || user_path(t, f->rsi, to) != 0) {
    f->rax = fs_fail(t);
    return;
  }
  {
    vfs_fs_t *src_fs = NULL, *dst_fs = NULL;
    UINT32 src = vfs_resolve_path(from, &src_fs);
    UINT32 dst = vfs_resolve_path(to, &dst_fs);
    if (src_fs == dst_fs && dst != 0u && src != dst && sched_fs_busy(dst_fs, dst)) {
      f->rax = (UINT64)(INT64)SVC_EBUSY;
      return;
    }
  }
  rc = vfs_mount_rename_path(from, to);
  if (rc == 0) {
    f->rax = 0;
    return;
  }
  if (rc == VFS_RENAME_EXDEV) {
    f->rax = (UINT64)FS_EXDEV;
    return;
  }
  if (rc == VFS_RENAME_NOSYS) {
    f->rax = (UINT64)FS_ENOTSUP;
    return;
  }
  f->rax = fs_fail(t);
}

/* ------------------------------------------------------------------ */
/* Mount points (SYS_MOUNT / SYS_UMOUNT / SYS_MOUNTS)                   */
/* ------------------------------------------------------------------ */

/* Short user strings (device / fstype) use the same bounded copy as paths,
 * but with their own small buffers and no UTF-8 path grammar. */
static int user_str(task_t *t, UINT64 va, char *dst, UINTN cap) {
  UINTN i;

  memset(dst, 0, cap);
  for (i = 0; i + 1u < cap; i++) {
    if (user_copy(t->cr3, va + i, &dst[i], 1u, 0) != 0) {
      return -1;
    }
    if (dst[i] == '\0') {
      return (i == 0u) ? -1 : 0;
    }
  }
  return -1;
}

static void sys_fs_mount(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  char dev[16];
  char fstype[12];

  if (t == NULL || !session_logged_in() ||
      user_path(t, f->rdi, path) != 0 ||
      user_str(t, f->rsi, dev, sizeof(dev)) != 0 ||
      user_str(t, f->rdx, fstype, sizeof(fstype)) != 0) {
    f->rax = fs_fail(t);
    return;
  }
  f->rax = (UINT64)(INT64)mountcfg_mount(path, dev, fstype);
}

static void sys_fs_umount(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];

  if (t == NULL || !session_logged_in() ||
      user_path(t, f->rdi, path) != 0) {
    f->rax = fs_fail(t);
    return;
  }
  f->rax = (UINT64)(INT64)mountcfg_umount(path);
}

/* Returns the number of active mounts; the array is a snapshot, so a
 * mount added between two calls cannot make the copy overflow. */
static void sys_fs_mounts(trap_frame_t *f) {
  task_t *t = sched_current();
  user_mount_t out[MOUNTCFG_MAX_ENTRIES];
  UINT32 cap = (UINT32)f->rsi;

  if (t == NULL || !session_logged_in() || cap == 0u) {
    f->rax = (UINT64)-1;
    return;
  }
  if (cap > MOUNTCFG_MAX_ENTRIES) {
    cap = MOUNTCFG_MAX_ENTRIES;
  }
  memset(out, 0, sizeof(out));
  (void)mountcfg_list(out, cap);
  f->rax = (user_copy(t->cr3, f->rdi, out,
                      (UINT64)cap * sizeof(user_mount_t), 1) == 0)
               ? (UINT64)vfs_mount_count()
               : (UINT64)-1;
}

/* Installer control. The pid check is the capability: only the process
 * apps_launch() started as "setup" can ask for a disk to be written, and
 * no other app can inherit it because the value is set at spawn time. */
static void sys_setup(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  op = f->rdi;
  UINT64  arg = f->rsi;
  UINT64  ptr = f->rdx;

  if (t == NULL || !install_owner(t->pid)) {
    f->rax = (UINT64)-1;
    return;
  }
  switch (op) {
  case INSTALL_OP_COUNT:
    f->rax = (UINT64)install_count();
    return;

  case INSTALL_OP_GET: {
    install_disk_t d;

    if (install_disk((UINT8)arg, &d) != 0 ||
        user_copy(t->cr3, ptr, &d, sizeof(d), 1) != 0) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = 0;
    return;
  }

  case INSTALL_OP_BEGIN:
    f->rax = (UINT64)(INT64)install_begin((UINT8)arg, (UINT8)ptr);
    return;

  case INSTALL_OP_LANG:
    install_set_language((UINT8)arg);
    f->rax = 0;
    return;

  case INSTALL_OP_TERMS:
    install_set_terms_accepted((UINT8)arg);
    f->rax = 0;
    return;

  case INSTALL_OP_STEP: {
    install_progress_t p;
    int phase = install_step(&p);

    if (ptr != 0 && user_copy(t->cr3, ptr, &p, sizeof(p), 1) != 0) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = (UINT64)(INT64)phase;
    return;
  }

  case INSTALL_OP_ABORT:
    f->rax = (UINT64)(INT64)install_abort();
    return;

  case INSTALL_OP_STAT: {
    install_progress_t p;

    if (install_progress(&p) != 0 ||
        user_copy(t->cr3, ptr, &p, sizeof(p), 1) != 0) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = 0;
    return;
  }

  case INSTALL_OP_RESET:
    f->rax = (UINT64)(INT64)install_reset();
    return;

  case INSTALL_OP_SET_PLAN: {
    install_part_t parts[INSTALL_MAX_PARTS];
    UINT64         n = arg;

    if (n > INSTALL_MAX_PARTS || (n != 0u && ptr == 0u) ||
        (n != 0u && user_copy(t->cr3, ptr, parts,
                              (UINT32)(n * sizeof(install_part_t)), 0) != 0)) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = (UINT64)(INT64)install_set_plan(n != 0u ? parts : NULL,
                                             (UINT32)n);
    return;
  }

  default:
    f->rax = (UINT64)-1;
    return;
  }
}

static void sys_power_off(trap_frame_t *f) {
  task_t *t = sched_current();
  if (t == NULL || !session_power_allowed(t->pid)) { f->rax = (UINT64)-1; return; }
  kputs("[POWER] user requested shutdown\n");
  power_off();
  f->rax = (UINT64)-1;
}

static void sys_power_reboot(trap_frame_t *f) {
  task_t *t = sched_current();
  if (t == NULL || !session_power_allowed(t->pid)) { f->rax = (UINT64)-1; return; }
  kputs("[POWER] user requested reboot\n");
  power_reboot();
  f->rax = (UINT64)-1;
}

static void sys_session(trap_frame_t *f) {
  task_t *t = sched_current();
  session_req_t req;
  INT32 rc;
  if (t == NULL || user_copy(t->cr3, f->rdi, &req, sizeof(req), 0) != 0) {
    kputs("[TRAP] session: request copy failed\n");
    f->rax = (UINT64)-1;
    return;
  }
  rc = session_handle(&req, t->pid);
  if (rc >= 0 && req.op == SESSION_OP_WHOAMI) {
    (void)user_copy(t->cr3, f->rdi, &req, sizeof(req), 1);
  }
  memset(&req, 0, sizeof(req));
  f->rax = (UINT64)(INT64)rc;
}

static void sys_getpid(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != 0) ? t->pid : 0u;
}

/* ipc_send(port, type | flags << 16, payload_va, len) */
static void sys_ipc_send(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8   payload[IPC_PAYLOAD_MAX];
  UINT32  len = (UINT32)f->r10;
  UINT64  src = f->rdx;

  if (t == 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  if (len > IPC_PAYLOAD_MAX) {
    f->rax = (UINT64)(INT64)IPC_EMSGSIZE;
    return;
  }
  memset(payload, 0, sizeof(payload));
  if (user_copy(t->cr3, src, payload, len, 0) != 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  f->rax = (UINT64)(INT64)ipc_send(f->rdi, t->pid, (UINT16)(f->rsi & 0xFFFFu),
                                   (UINT16)(f->rsi >> 16), payload, len);
}

/* ipc_recv(port, buf_va, cap, flags). port 0 means the caller's inbox.
 * A blocking call with an empty queue parks the task and rewinds RIP, so
 * this same instruction runs again once a message lands. */
static void sys_ipc_recv(trap_frame_t *f) {
  task_t    *t = sched_current();
  ipc_msg_t  msg;
  UINT64     port = f->rdi;
  UINT32     cap = (UINT32)f->rdx;
  UINT32     flags = (UINT32)f->r10;
  int        rc;

  if (t == 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  if (port == 0) {
    port = t->pid;
  }
  if (cap < IPC_HDR_SIZE) {
    f->rax = (UINT64)(INT64)IPC_EMSGSIZE;
    return;
  }
  /* A previous park reports its error here, once - but only when the inbox
   * is genuinely empty. sched_expire_waiters() cannot know whether the
   * message being waited for arrived in the same instant the deadline
   * passed, and answering "timed out" while the answer was already queued
   * turned a delivered reply into a failed Win::create(). Data wins: drain
   * first, and fall back to the error only on an empty queue. */
  if (t->wait_err != 0) {
    int err = t->wait_err;

    t->wait_err = 0;
    rc = ipc_recv(port, &msg, 0);
    if (rc == IPC_EAGAIN) {
      f->rax = (UINT64)(INT64)err;
      return;
    }
    if (rc < 0) {
      f->rax = (UINT64)(INT64)rc;
      return;
    }
    ipc_note_late_delivery();
  } else {
    rc = ipc_recv(port, &msg, (flags & IPC_F_BLOCK) != 0u);
    if (rc == IPC_ERETRY) {
      /* Rewind to the `syscall` instruction and leave RAX alone: it still
       * holds the syscall number, which is exactly what the replay needs.
       * The other argument registers were never touched either. */
      f->rip -= SYSCALL_INSN_LEN;
      return;
    }
    if (rc < 0) {
      f->rax = (UINT64)(INT64)rc;
      return;
    }
  }
  {
    UINT32 total = (UINT32)IPC_HDR_SIZE + (UINT32)rc;
    UINT8  frame[IPC_HDR_SIZE + IPC_PAYLOAD_MAX];

    if (total > sizeof(frame)) {
      total = (UINT32)sizeof(frame);
    }
    memcpy(frame, &msg.hdr, IPC_HDR_SIZE);
    memcpy(frame + IPC_HDR_SIZE, msg.payload, (UINT64)rc);
    if (total > cap) {
      total = cap; /* the caller gets a truncated payload, not a fault */
    }
    if (user_copy(t->cr3, f->rsi, frame, total, 1) != 0) {
      f->rax = (UINT64)(INT64)IPC_EBADF;
      return;
    }
  }
  f->rax = (UINT64)rc;
}

/* ipc_lookup(name_va) -> port id, or IPC_ENOENT. */
static void sys_ipc_lookup(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[IPC_NAME_MAX];
  UINT64  id = 0;
  int     i;

  if (t == 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  memset(name, 0, sizeof(name));
  if (user_copy(t->cr3, f->rdi, name, sizeof(name) - 1u, 0) != 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  for (i = 0; i < (int)sizeof(name); i++) {
    if (name[i] == '\0') {
      break;
    }
  }
  if (i == (int)sizeof(name)) {
    name[sizeof(name) - 1u] = '\0';
  }
  if (ipc_port_lookup(name, &id) != IPC_OK) {
    f->rax = (UINT64)(INT64)IPC_ENOENT;
    return;
  }
  f->rax = id;
}

/* ipc_stats(buf_va, cap) -> bytes written. */
static void sys_ipc_stats(trap_frame_t *f) {
  task_t            *t = sched_current();
  const ipc_stats_t *s = ipc_stats();
  UINT32             cap = (UINT32)f->rdx;
  UINT32             n = (UINT32)sizeof(*s);

  if (t == 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  if (cap < n) {
    n = cap;
  }
  if (user_copy(t->cr3, f->rsi, (void *)s, n, 1) != 0) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  f->rax = n;
}

static void sys_yield_call(trap_frame_t *f) {
  f->rax = 0;
  /* B-34: an idle task that yields with nothing else runnable would be
   * picked again immediately. Park it until the next tick so the machine
   * can hlt; anything that becomes runnable in between wakes the scheduler
   * through the ordinary path. */
  if (sched_yield_is_idle_only() != 0) {
    sched_park(0, 1);
    return;
  }
  sched_yield();
}

static void sys_exit_call(trap_frame_t *f) {
  /* Exit is routed through the scheduler so task-owned state is retired in
   * one place, including the inbox and named IPC ports; the syscall does not
   * return to user code after the scheduler switches away. */
  sched_exit_current((int)(UINT32)f->rdi);
  f->rax = 0;
}

/* Run a PE32 executable directly from the VFS. The leaf name becomes the
 * task name, so the task manager and a second-launch check see the file the
 * caller asked for. Only signed-off FAT/NovusFS paths can reach this call:
 * the same login and path checks as every other file syscall apply. */
static void sys_pe32_exec(trap_frame_t *f) {
  task_t *t = sched_current();
  char path[FS_PATH_MAX];
  char name[16];
  UINT32 i, n = 0u;

  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, path) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  for (i = 0u; path[i] != '\0'; i++) {
    if (path[i] == '/') n = 0u;
    else if (n + 1u < sizeof(name)) name[n++] = path[i];
  }
  name[n] = '\0';
  if (n == 0u) { f->rax = (UINT64)-1; return; }
  f->rax = (pe_exec_path(name, path) == 0) ? 0u : (UINT64)-1;
}

typedef void (*sys_fn_t)(trap_frame_t *);

/* sleep(ticks) - B-36. A window application has to refresh on a clock ("the
 * stats page once every 40 ticks"), but the only clock a client could reach
 * was `yield`, so every app wrote `idle += 1; yield()` and the 40 then
 * counted *loop iterations*, not ticks: the settings window repainted
 * itself every few hundred microseconds, which is where the 35 000 refused
 * IPC sends per second came from. Parking for a tick is the primitive the
 * app loops actually need.
 *
 * The park is the same replay contract ipc_recv uses: the frame is rewound
 * to the `syscall` instruction, and the deadline expiry leaves
 * IPC_ETIMEDOUT in wait_err as the "you slept, carry on" marker. */
static void sys_sleep_call(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  ticks = f->rdi;

  if (t == NULL) {
    f->rax = (UINT64)(INT64)IPC_EBADF;
    return;
  }
  if (t->wait_err != 0) {
    t->wait_err = 0;
    f->rax = 0;
    return;
  }
  if (ticks == 0u) {
    f->rax = 0;
    return;
  }
  if (ticks > 6000u) {
    ticks = 6000u; /* a minute: no caller may park the desktop forever */
  }
  sched_park(0, (UINT32)ticks);
  f->rip -= SYSCALL_INSN_LEN;
}

typedef struct {
  UINT32      num;
  const char *name; /* what the log calls it */
  sys_fn_t    fn;
} sys_ent_t;

/* Static staging for LIST replies (64 * 84 bytes), kept off the stack. */
static user_update_info_t g_update_info[NOVU_INDEX_MAX];

static void fill_info(user_update_info_t *di, const novus_index_record_t *r) {
  UINT32 i;
  __builtin_memcpy(di->uuid, r->uuid, 8);
  di->type = r->type;
  di->level = r->level;
  di->state = r->state;
  di->lock = r->lock | (r->reserved[0] ? NOVU_INFO_REMOTE : 0u);
  di->installed_at = r->installed_at;
  di->expires_at = r->expires_at;
  di->before_ver = r->before_ver;
  di->after_ver = r->after_ver;
  for (i = 0; i < 48; i++) di->name[i] = r->name[i];
}

/* Update service control ABI (NOVU_OP_*). rdi = req, rsi = info out,
 * rdx = info capacity (records). */
static void sys_update_call(trap_frame_t *f) {
  task_t *t = sched_current();
  user_update_req_t req;
  if (t == NULL || user_copy(t->cr3, f->rdi, &req, sizeof(req), 0) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  /* A CHECK only arms the state machine (the tick cannot read files or drive
   * TCP); the scan runs here, on the first update syscall after the press,
   * and any pending journal write goes out with it. */
  novu_service_work();
  switch (req.op) {
    case NOVU_OP_STATUS: {
      const novu_service_t *s = novu_service_get();
      f->rax = (UINT64)s->state;
      break;
    }
    case NOVU_OP_LIST: {
      UINT32 cap = (UINT32)f->rdx;
      UINT32 n = novu_index_count();
      UINT32 i;
      if (cap > n) cap = n;
      if (cap > NOVU_INDEX_MAX) cap = NOVU_INDEX_MAX;
      for (i = 0; i < cap; i++) {
        const novus_index_record_t *r = novu_index_get(i);
        if (r != 0) fill_info(&g_update_info[i], r);
      }
      if (cap != 0 && user_copy(t->cr3, f->rsi, g_update_info,
                                (UINT64)cap * sizeof(user_update_info_t),
                                1) != 0) {
        f->rax = (UINT64)-1;
        return;
      }
      f->rax = (UINT64)n; /* total records, even if capped */
      break;
    }
    case NOVU_OP_CHECK:
      novu_service_request_check();
      f->rax = 0;
      break;
    case NOVU_OP_INSTALL:
      f->rax = session_logged_in() ? (UINT64)(INT64)novu_service_install_remote(req.uuid)
                                   : (UINT64)-1;
      break;
    case NOVU_OP_ROLLBACK:
      f->rax = session_logged_in() ? (UINT64)(INT64)novu_apply_undo_last(req.uuid)
                                   : (UINT64)-1;
      break;
    case NOVU_OP_APPLY_LOCAL:
      if (!session_logged_in() || req.path[0] != '/' ||
          bounded_strlen(req.path, sizeof(req.path)) == sizeof(req.path)) {
        f->rax = (UINT64)-1;
      } else {
        f->rax = (UINT64)(INT64)novu_apply_path(req.path);
      }
      break;
    case NOVU_OP_DEFER:
      novu_queue_defer(req.uuid);
      f->rax = 0;
      break;
    case NOVU_OP_IGNORE:
      novu_queue_ignore(req.uuid);
      f->rax = 0;
      break;
    default:
      f->rax = (UINT64)-1; /* ENOSYS until the transport/UI path lands */
      break;
  }
}

/* HTTPS client control ABI (NOVU_HTTP_*): rdi = req, rsi = out, rdx = cap.
 * Only IPv4 literals are accepted here; DNS resolution is a separate step.
 * Without an installed cabundle https_get fails closed (returns -1). */
static UINT8 g_https_buf[NET_HTTP_MAX];

static void sys_https_call_body(trap_frame_t *f) {
  task_t *t = sched_current();
  user_https_req_t req;
  UINT32 ip = 0;
  UINT32 cap;
  UINT16 dport;
  int rc, plain;

  kputs("[HTTP] enter\n");
  if (t == NULL || user_copy(t->cr3, f->rdi, &req, sizeof(req), 0) != 0) {
    kputs("[HTTP] bad request copy\n");
    f->rax = (UINT64)-1;
    return;
  }  /* Both strings are fixed-size fields, and the parser below walks `host`
   * until it meets a NUL. A copy that used up the whole field has no
   * terminator inside it, so accepting it means reading past the struct -
   * and `https_get` would then send those bytes as the SNI name. */
  if (bounded_strlen(req.host, sizeof(req.host)) >= sizeof(req.host) ||
      bounded_strlen(req.path, sizeof(req.path)) >= sizeof(req.path) ||
      bounded_strlen(req.cookie, sizeof(req.cookie)) >= sizeof(req.cookie)) {
    kputs("[HTTP] unterminated host/path/cookie\n");
    f->rax = (UINT64)-1;
    return;
  }
  /* rdx is the caller's buffer size; the struct carries its own cap and the
   * smaller of the two wins. A zero cap has nowhere to put a body, which is
   * a caller bug, not "use the kernel's buffer instead". */
  cap = (UINT32)f->rdx;
  if (req.response_cap != 0u && req.response_cap < cap) {
    cap = req.response_cap;
  }
  if (cap == 0u) {
    kputs("[HTTP] zero response cap\n");
    f->rax = (UINT64)-1;
    return;
  }
  if (cap > (UINT32)sizeof(g_https_buf)) {
    cap = (UINT32)sizeof(g_https_buf);
  }
  /* An IPv4 literal and "localhost" are answered without a query (net_dns.c
   * explains why: RFC 6761 6.5 for the name, RFC 3986 3.2.2 for the root dot). */
  if (net_host_addr(req.host, &ip) == 0) {
    UINT64 give_up;
    if (net_dns_resolve(req.host) != 0) {
      kputs("[HTTP] dns submit failed\n");
      f->rax = (UINT64)-3; /* the name did not resolve, not "the link is down" */
      return;
    }
    /* Drive the network from here. The resolver is advanced by net_tick(), and
     * the caller is a task sitting inside its own syscall: nothing else is
     * guaranteed to run the tick while it waits, so a lookup could sit at
     * state 1 until the retry deadline expired with the reply never read -
     * which is what "dns timeout" on a working link looked like. Bounded by the
     * clock for the same reason the connect loop is: a spin count measures the
     * host's speed, not the network's patience. */
    give_up = cpu_uptime_us() + 5000000ull;
    {
      UINT64 kick_at = 0;

      while (net_dns_status() == 1 || net_dns_status() == 4) {
        UINT64 now = cpu_uptime_us();

        /* A truncated answer means the resolver needs one more round trip over
         * TCP. It cannot take it inside the packet dispatch (net_dns_input runs
         * under net_tick), so the retry belongs here, where the task is already
         * waiting and the stack is free to drive the connection. */
        if (net_dns_status() == 4) {
          (void)net_dns_tcp();
          break;
        }
        net_tick();
        /* The first send can be lost to an aged-out ARP entry for the server
         * (net_send_ip returns -2 and the datagram is gone), and the tick's own
         * retry is a second away at best. Resending every quarter second makes
         * the lookup survive that window instead of reporting a timeout on a
         * link that is up. */
        if (now >= kick_at) {
          (void)net_dns_kick();
          kick_at = now + 250000ull;
        }
        sched_yield();
        if (now > give_up) {
          kputs("[HTTP] dns timeout\n");
          f->rax = (UINT64)-3;
          return;
        }
      }
    }
    if (net_dns_status() != 2) {
      kputs("[HTTP] dns unresolved\n");
      f->rax = (UINT64)-3;
      return;
    }
    ip = net_dns_addr();
  }
  plain = (req.reserved & NOVU_HTTP_FLAG_PLAIN) != 0u;
  /* A plain request has no certificate to verify, so the cabundle gate that
   * guards TLS must not apply to it. */
  if (!plain && net_http_ready() == 0) {
    kputs("[HTTP] no cabundle\n");
    f->rax = (UINT64)-1; /* no cabundle: fail closed */
    return;
  }
  dport = (UINT16)(req.port != 0u ? req.port
                                  : (plain ? NET_HTTP_PORT_PLAIN
                                           : NET_HTTP_PORT_TLS));
  /* Report the transport stage, not caller-controlled URLs or credentials. */
  klog_emit(KLOG_DEBUG, plain ? "[HTTP] sending HTTP request"
                              : "[HTTP] sending HTTPS request");
  if (plain) {
    rc = http_get_ex(ip, dport, req.host, req.path, req.cookie, g_https_buf, cap);
  } else if ((req.reserved & NOVU_HTTP_FLAG_H3) != 0u) {
    /* Try HTTP/3 over QUIC first, then fall back to HTTPS over TCP/TLS.
     * The flag is a preference, not a requirement: a server without QUIC or
     * a UDP-blocked network still gets the page through the TLS path. */
    klog_emit(KLOG_DEBUG, "[HTTP] trying HTTP/3 (QUIC)");
    rc = https_get_h3_ex(ip, dport, req.host, req.path, req.cookie, 0u,
                         g_https_buf, cap);
    if (rc <= 0) {
      kputs("[HTTP] h3 failed, fallback tls\n");
      rc = https_get_ex(ip, dport, req.host, req.path, req.cookie, 0u,
                        g_https_buf, cap);
    }
  } else {
    rc = https_get_ex(ip, dport, req.host, req.path, req.cookie, 0u, g_https_buf, cap);
  }
  /* Signed print: kputs_dec takes an unsigned value, so a failed fetch used to
   * read "rc=18446744073709551615" instead of "-1" - the one log line a reader
   * checks first was the least readable in the whole path. */
  kputs("[HTTP] rc=");
  if (rc < 0) {
    kputs("-");
    kputs_dec((UINT64)(-rc));
  } else {
    kputs_dec((UINT64)rc);
  }
  kputs("\n");
  if (rc <= 0) {
    f->rax = (UINT64)-1;
    return;
  }
  if (user_copy(t->cr3, f->rsi, g_https_buf, (UINT64)rc, 1) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  f->rax = (UINT64)rc;
}

/* B-34: the request path is the one place whose failure the ABI reports as a
 * bare -1, so its lines must reach the port even after the boot budget has
 * been spent. Marking the whole call gives every failure point inside
 * https_get the same treatment without threading a flag through it, and the
 * brief is bounded, so a path that hangs cannot re-open the flood. */
static void sys_https_call(trap_frame_t *f) {
  int marked = serial_urgent_begin();
  sys_https_call_body(f);
  if (marked) {
    serial_urgent_end();
  }
}

static UINT8 g_netproto_buf[NETPROTO_RX_MAX];

static void sys_netproto_call_body(trap_frame_t *f) {
  task_t *t = sched_current();
  user_netproto_req_t req;
  UINT32 ip = 0;
  UINT32 cap;
  UINT32 timeout;
  UINT16 port;
  int rc;

  if (t == NULL || user_copy(t->cr3, f->rdi, &req, sizeof(req), 0) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  if ((req.mode != NETPROTO_MODE_TCP && req.mode != NETPROTO_MODE_UDP) ||
      req.port == 0u || req.tx_len > NETPROTO_TX_MAX ||
      bounded_strlen(req.host, sizeof(req.host)) >= sizeof(req.host)) {
    f->rax = (UINT64)-1;
    return;
  }
  cap = (UINT32)f->rdx;
  if (cap == 0u) {
    f->rax = (UINT64)-1;
    return;
  }
  if (cap > (UINT32)sizeof(g_netproto_buf)) {
    cap = (UINT32)sizeof(g_netproto_buf);
  }
  if (net_host_addr(req.host, &ip) == 0) {
    UINT64 give_up;
    UINT64 kick_at = 0;

    if (net_dns_resolve(req.host) != 0) {
      f->rax = (UINT64)-3;
      return;
    }
    give_up = cpu_uptime_us() + 5000000ull;
    while (net_dns_status() == 1 || net_dns_status() == 4) {
      UINT64 now = cpu_uptime_us();
      if (net_dns_status() == 4) {
        (void)net_dns_tcp();
        break;
      }
      net_tick();
      if (now >= kick_at) {
        (void)net_dns_kick();
        kick_at = now + 250000ull;
      }
      sched_yield();
      if (now > give_up) {
        f->rax = (UINT64)-3;
        return;
      }
    }
    if (net_dns_status() != 2) {
      f->rax = (UINT64)-3;
      return;
    }
    ip = net_dns_addr();
  }
  port = req.port;
  timeout = req.timeout_ms;
  if (timeout == 0u) {
    timeout = 5000u;
  }
  if (timeout < 100u) {
    timeout = 100u;
  }
  if (timeout > 30000u) {
    timeout = 30000u;
  }
  if (req.mode == NETPROTO_MODE_TCP) {
    rc = net_proto_tcp(ip, port, req.tx, req.tx_len, g_netproto_buf, cap, timeout);
  } else {
    rc = net_proto_udp(ip, port, req.tx, req.tx_len, g_netproto_buf, cap, timeout);
  }
  kputs("[NETPROTO] mode=");
  kputs_dec((UINT64)req.mode);
  kputs(" rc=");
  if (rc < 0) {
    kputs("-");
    kputs_dec((UINT64)(-rc));
  } else {
    kputs_dec((UINT64)rc);
  }
  kputs("\n");
  if (rc < 0) {
    f->rax = (UINT64)rc;
    return;
  }
  if (rc > 0 && user_copy(t->cr3, f->rsi, g_netproto_buf, (UINT64)rc, 1) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  f->rax = (UINT64)rc;
}

static void sys_netproto_call(trap_frame_t *f) {
  sys_netproto_call_body(f);
}

/* SYS_FTPD: control the built-in FTP server. op 0 start(port), 1 stop,
 * 2 status (copies user_ftp_status_t to rdx when rcx is large enough). */
static void sys_ftpd_call(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 op = f->rdi;
  UINT16 port = (UINT16)f->rsi;

  if (op == 0u) {
    f->rax = (UINT64)(INT64)net_ftp_start(port);
    return;
  }
  if (op == 1u) {
    net_ftp_stop();
    f->rax = 0u;
    return;
  }
  if (op == 2u) {
    user_ftp_status_t st;
    if (t == NULL || f->rcx < sizeof(st) || f->rdx == 0u) {
      f->rax = (UINT64)-1;
      return;
    }
    st.active = (UINT32)net_ftp_active();
    st.port = (UINT32)net_ftp_port();
    st.data_connected = (UINT32)net_ftp_data_connected();
    st.commands = net_ftp_commands();
    st.files_sent = net_ftp_files_sent();
    st.files_recv = net_ftp_files_recv();
    if (user_copy(t->cr3, f->rdx, &st, sizeof(st), 1) != 0) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)-1;
}

/* SYS_SMBD: control the built-in SMB2 server. op 0 start(port), 1 stop,
 * 2 status (copies user_smb_status_t to rdx when rcx is large enough). */
static void sys_smbd_call(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 op = f->rdi;
  UINT16 port = (UINT16)f->rsi;

  if (op == 0u) {
    f->rax = (UINT64)(INT64)net_smb_start(port);
    return;
  }
  if (op == 1u) {
    net_smb_stop();
    f->rax = 0u;
    return;
  }
  if (op == 2u) {
    user_smb_status_t st;
    if (t == NULL || f->rcx < sizeof(st) || f->rdx == 0u) {
      f->rax = (UINT64)-1;
      return;
    }
    st.active = (UINT32)net_smb_active();
    st.port = (UINT32)net_smb_port();
    st.connected = (UINT32)net_smb_connected();
    st.connections = net_smb_connections();
    st.requests = net_smb_requests();
    st.reads = net_smb_reads();
    st.writes = net_smb_writes();
    st.dialect = net_smb_dialect();
    if (user_copy(t->cr3, f->rdx, &st, sizeof(st), 1) != 0) {
      f->rax = (UINT64)-1;
      return;
    }
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)-1;
}

/* Serial console for the no-graphics shell. op 0 writes a byte buffer to
 * COM1 (raw: the driver turns '\\n' into CRLF); op 1 drains the RX queue
 * into a buffer, non-blocking, and returns the byte count (0 when empty).
 * Unlike SYS_WRITE's prefixed serial output, this also drives the on-screen
 * console. Neither syscall writes trusted kernel log records. */
static void sys_console(trap_frame_t *f) {
  UINT64 cr3 = (sched_current() != 0) ? sched_current()->cr3 : 0;
  UINT64 op = f->rdi;
  UINT64 len = f->rdx;
  UINT8  tmp[128];
  /* Input source of the console shell: 0 = display (PS/2 keyboard),
   * 1 = serial line. Output goes only to the device the user typed on,
   * so the two consoles never interleave or echo into each other. */
  static int console_input_dev = -1;

  if (cr3 == 0) {
    f->rax = (UINT64)-1;
    return;
  }
  if (op == 0u) { /* write: to the on-screen console (mirrored to serial) */
    UINT64 done = 0;

    while (done < len) {
      UINT64 chunk = len - done;

      if (chunk > sizeof(tmp)) {
        chunk = sizeof(tmp);
      }
      if (user_copy(cr3, f->rsi + done, tmp, chunk, 0) != 0) {
        f->rax = (UINT64)-1;
        return;
      }
      if (vga_text_active() != 0 && console_input_dev == 0) {
        vga_con_out(tmp, (UINT32)chunk);
      } else if (vga_text_active() != 0 && console_input_dev < 0) {
        /* No input yet (banner / login prompt): show it on both the
         * display and the serial line so neither console appears hung. */
        vga_con_out(tmp, (UINT32)chunk);
        for (UINT64 k = 0u; k < chunk; k++) {
          serial_putc((char)tmp[k]);
        }
      } else if (vga_text_active() == 0) {
        con_out(tmp, (UINT32)chunk);
      } else {
        for (UINT64 k = 0u; k < chunk; k++) {
          serial_putc((char)tmp[k]);
        }
      }
      done += chunk;
    }
    f->rax = len;
  } else if (op == 1u) { /* read: keyboard when a console is bound, else serial */
    UINT64 got = 0;

    /* The input queue is shared by every console-bound task. Without this
     * check any program could drain keystrokes typed into another one.
     * Output (op 0) stays open: console_write() is how apps print to COM1. */
    if (uid_has(uid_current(), UID_CAP_DIAG) == 0) {
      f->rax = (UINT64)-1;
      return;
    }
    while (got < len) {
      UINT64 room = len - got;
      UINT64 n = 0;

      if (room > sizeof(tmp)) {
        room = sizeof(tmp);
      }
      if (vga_text_active() != 0) {
        n = vga_con_read(tmp, (UINT32)room);
        if (n > 0u) {
          console_input_dev = 0;
        } else {
          while (n < room) {
            int r = serial_getc();
            if (r < 0) {
              break;
            }
            tmp[n++] = (UINT8)r;
          }
          if (n > 0u) {
            console_input_dev = 1;
          }
        }
      } else if (con_ready()) {
        n = con_in_read(tmp, (UINT32)room);
        if (n > 0u) console_input_dev = 1;
      } else {
        int r;
        while (n < room) {
          r = serial_getc();
          if (r < 0) {
            break;
          }
          tmp[n] = (UINT8)r;
          n++;
        }
      }
      if (n == 0u) {
        break;
      }
      if (user_copy(cr3, f->rsi + got, tmp, n, 1) != 0) {
        f->rax = (UINT64)-1;
        return;
      }
      got += n;
    }
    f->rax = got;
  } else if (op == 2u) { /* takeover: clear display, logs to serial only */
    if (vga_text_active() != 0) {
      vga_text_takeover();
      console_input_dev = -1;
    }
    f->rax = 0;
  } else {
    f->rax = (UINT64)-1;
  }
}

/* README part 8: one numbered table, one ABI. A new call is a new row;
 * nothing else in the kernel needs to know its number. */
static void sys_dmesg(trap_frame_t *f) {
  task_t *t = sched_current();
  char buf[KLOG_SNAPSHOT_CAP];
  UINT32 n;

  if (t == NULL || f->rdi == 0u || f->rsi == 0u || f->rsi > sizeof(buf)) {
    f->rax = (UINT64)-1;
    return;
  }
  if (f->rdx > 1u || f->r10 != 0u) {
    f->rax = (UINT64)(INT64)SVC_EINVAL;
    return;
  }
  n = f->rdx != 0u ? klog_store_previous(buf, (UINT32)f->rsi)
                   : klog_public_snapshot(buf, (UINT32)f->rsi);
  f->rax = user_copy(t->cr3, f->rdi, buf, n + 1u, 1) == 0
               ? n : (UINT64)-1;
}

static void sys_ps(trap_frame_t *f) {
  task_t *t = sched_current();
  sched_process_info_t records[SCHED_MAX_TASKS];
  UINT32 count;

  if (t == NULL || f->rdi == 0u || f->rsi == 0u || f->rsi > SCHED_MAX_TASKS) {
    f->rax = (UINT64)-1;
    return;
  }
  count = sched_process_list(records, (UINT32)f->rsi);
  f->rax = user_copy(t->cr3, f->rdi, records, count * sizeof(records[0]), 1) == 0
               ? count : (UINT64)-1;
}

static void sys_mmap(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = t != NULL ? (UINT64)vm_anon_map(&t->space, f->rdi, f->rsi)
                     : (UINT64)-1;
}

static void sys_munmap(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = t != NULL ? (UINT64)vm_anon_unmap(&t->space, f->rdi, f->rsi)
                     : (UINT64)-1;
}

static void sys_fork(trap_frame_t *f) {
  f->rax = (UINT64)sched_fork(f);
}

static void sys_wait(trap_frame_t *f) {
  f->rax = (UINT64)sched_wait(f->rdi);
}

/* waitpid(pid, status, options).
 *
 * The old wait() could only be asked for one specific child and could
 * only block. waitpid is the general form: any child, non-blocking, and
 * a place for the exit status. It returns the pid of the child it
 * collected, 0 when WNOHANG found nothing ready, and -ECHILD when the
 * caller has no child at all. */
static void sys_waitpid(trap_frame_t *f) {
  f->rax = (UINT64)sched_waitpid((INT64)f->rdi, (UINT32)f->rdx, f->rsi);
}

/* kill(pid, sig) - raise a signal at a process. */
static void sys_kill(trap_frame_t *f) {
  f->rax = (UINT64)(INT64)signal_raise(f->rdi, 0u, (UINT32)f->rsi);
}

/* tgkill(tgid, tid, sig) - raise a signal at one thread. */
static void sys_tgkill(trap_frame_t *f) {
  f->rax = (UINT64)(INT64)signal_raise(f->rdi, f->rsi, (UINT32)f->rdx);
}

/* sigaction(sig, act, oldact).
 *
 * The disposition is a user address: the handler runs in user space, in
 * the task's own address space, with the signal number in its first
 * argument. */
static void sys_sigaction(trap_frame_t *f) {
  task_t *t = sched_current();
  user_sigaction_t act;
  user_sigaction_t old;
  UINT32 sig = (UINT32)f->rdi;

  f->rax = (UINT64)(INT64)SVC_EINVAL;
  if (t == NULL || sig == 0u || sig >= NSIG) {
    return;
  }
  memset(&act, 0, sizeof(act));
  if (f->rsi != 0u) {
    if (user_copy(t->cr3, f->rsi, &act, sizeof(act), 0) != 0) {
      f->rax = (UINT64)(INT64)SVC_EFAULT;
      return;
    }
  }
  memset(&old, 0, sizeof(old));
  if (signal_set_action(&t->sig, sig, act.handler, act.flags, act.mask,
                        f->rdx != 0u ? &old : 0) != 0) {
    f->rax = (UINT64)(INT64)SVC_EINVAL;
    return;
  }
  if (f->rdx != 0u) {
    if (user_copy(t->cr3, f->rdx, &old, sizeof(old), 1) != 0) {
      f->rax = (UINT64)(INT64)SVC_EFAULT;
      return;
    }
  }
  f->rax = 0;
}

/* sigprocmask(how, set, oldset) - change the blocked set. */
static void sys_sigprocmask(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 set = 0u;
  UINT64 old = 0u;

  f->rax = (UINT64)(INT64)SVC_EINVAL;
  if (t == NULL) {
    return;
  }
  if (f->rsi != 0u) {
    if (user_copy(t->cr3, f->rsi, &set, sizeof(set), 0) != 0) {
      f->rax = (UINT64)(INT64)SVC_EFAULT;
      return;
    }
  }
  if (signal_set_mask(&t->sig, (UINT32)f->rdi, set,
                      f->rdx != 0u ? &old : 0) != 0) {
    return;
  }
  if (f->rdx != 0u) {
    if (user_copy(t->cr3, f->rdx, &old, sizeof(old), 1) != 0) {
      f->rax = (UINT64)(INT64)SVC_EFAULT;
      return;
    }
  }
  f->rax = 0;
}

/* sigpending(set) - the signals that are waiting to be delivered. */
static void sys_sigpending(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 pending;

  f->rax = (UINT64)(INT64)SVC_EFAULT;
  if (t == NULL || f->rdi == 0u) {
    return;
  }
  pending = signal_pending_mask(&t->sig);
  if (user_copy(t->cr3, f->rdi, &pending, sizeof(pending), 1) != 0) {
    return;
  }
  f->rax = 0;
}

/* clone(entry, arg, stack) - start a thread in this address space.
 *
 * The thread shares the caller's pages, gets its own task slot and its
 * own register state, and begins at `entry` with `arg` in RDI. The
 * stack is the caller's: it lives in the shared address space, so the
 * caller maps it. */
static void sys_clone(trap_frame_t *f) {
  f->rax = (UINT64)sched_clone_thread(f, f->rdi, f->rsi, f->rdx);
}

/* execve(path) - replace the running image.
 *
 * The pid, the identity and the open descriptors stay; the pages, the
 * signal dispositions and the instruction pointer do not. */
static void sys_execve(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[FS_PATH_MAX];

  f->rax = (UINT64)(INT64)SVC_EINVAL;
  if (t == NULL || !session_logged_in() || user_path(t, f->rdi, path) != 0) {
    f->rax = (UINT64)(INT64)SVC_EFAULT;
    return;
  }
  f->rax = (UINT64)(INT64)sched_exec_current(f, path);
}

/* clock_gettime(id, ts) - read a clock by id. */
static void sys_clock_gettime(trap_frame_t *f) {
  task_t *t = sched_current();
  clock_ts_t ts;
  user_timespec_t result;

  f->rax = (UINT64)(INT64)SVC_EINVAL;
  if (t == NULL || f->rsi == 0u) {
    return;
  }
  if (f->rdi > CLOCK_BOOTTIME || clock_gettime((UINT32)f->rdi, &ts) != 0) {
    return;
  }
  result = (user_timespec_t){ts.sec, ts.nsec, 0};
  if (user_copy(t->cr3, f->rsi, &result, sizeof(result), 1) != 0) {
    f->rax = (UINT64)(INT64)SVC_EFAULT;
    return;
  }
  f->rax = 0;
}

/* gettimeofday(tv) - the wall clock, with microseconds. */
static void sys_gettimeofday(trap_frame_t *f) {
  task_t *t = sched_current();
  user_timeval_t tv;

  f->rax = (UINT64)(INT64)SVC_EFAULT;
  if (t == NULL || f->rdi == 0u) {
    return;
  }
  {
    INT64 ns = clock_realtime_ns();

    tv.sec = ns / 1000000000LL;
    tv.usec = (ns % 1000000000LL) / 1000LL;
  }
  if (user_copy(t->cr3, f->rdi, &tv, sizeof(tv), 1) != 0) {
    return;
  }
  f->rax = 0;
}

/* workrun() - drain the kernel work queue.
 *
 * The queue is what the timer interrupt posts to when it has work that
 * may block. Draining it here means the work runs in task context, which
 * is the whole point: the timer interrupt must not wait for a disk. */
static void sys_workrun(trap_frame_t *f) {
  task_t *t = sched_current();
  if (t == NULL || t->uid != UID_KERNEL || !t->tick_worker) {
    f->rax = (UINT64)(INT64)SVC_EPERM;
    return;
  }
  f->rax = (UINT64)workqueue_run(WORKQUEUE_MAX);
#if CONFIG_NOVUS_IRQ
  /* Report once from task context, after the worker has made progress. */
  static int reported;
  if (!reported && workqueue_ran() >= 10u) {
    irq_stats_t st;
    reported = 1;
    irq_stats(&st);
    kputs("[TIME] worker ticks="); kputs_dec(sched_ticks());
    kputs(" recovered="); kputs_dec(sched_lost_ticks());
    kputs(" irq="); kputs_dec(st.dispatches);
    kputs(" unhandled="); kputs_dec(st.unhandled);
    kputs(" lost="); kputs_dec(st.lost);
    kputs(" storms="); kputs_dec(st.storms);
    kputs(" violations="); kputs_dec(irqctx_violations());
    kputs(" dropped="); kputs_dec(workqueue_dropped());
    kputs("\n");
  }
#endif
}

static void sys_tz(trap_frame_t *f) {
  f->rax = (UINT64)-1;
  if (f->rdi == 0u && f->rsi == 0u) f->rax = (UINT64)rtc_tz_hours();
  if (f->rdi == 1u) f->rax = (UINT64)rtc_tz_set(f->rsi);
}

static void sys_localtime(trap_frame_t *f) {
  rtc_calendar_t now;
  task_t *t = sched_current();

  f->rax = (UINT64)-1;
  if (t != NULL && f->rdi != 0u && f->rsi == sizeof(now) &&
      rtc_calendar_read(1, &now) &&
      user_copy(t->cr3, f->rdi, &now, sizeof(now), 1) == 0) f->rax = 0;
}

/* The renderer may be using a TrueType face whose ASCII advance is not the
 * bitmap font's 6 px (Noto Sans SC gives 8 px for 'A'). Applications that
 * place a caret or wrap a line need the same advance the renderer uses, so
 * publish the first 256 codepoints once instead of guessing. */
static void sys_font_table(trap_frame_t *f) {
  static int  logged;
  UINT16      table[256];
  UINT32      cp;
  task_t     *t = sched_current();

  f->rax = (UINT64)-1;
  if (t == NULL || f->rdi == 0u) {
    return;
  }
  for (cp = 0u; cp < 256u; cp++) {
    table[cp] = (UINT16)nd_char_adv(cp, 1u);
  }
  if (user_copy(t->cr3, f->rdi, table, sizeof(table), 1) == 0) {
    if (logged == 0) {
      logged = 1;
      kputs("[SVC] font table: A=");
      kputs_hex(table['A']);
      kputs("px, space=");
      kputs_hex(table[' ']);
      kputs("px\n");
    }
    f->rax = 0;
  }
}

/* SYS_TUNE(id, set, value): a process tunes only itself.
 *   id = TUNE_ID_PRIO  value 0..3    set -> 0, query -> current class
 *   id = TUNE_ID_SLICE value 0..32   set -> 0, query -> configured override
 *   id = TUNE_ID_RESET set=1         back to NORMAL / auto slice
 *   id = TUNE_ID_MODE  set=0 query -> global mode; set=1 -> EPERM (global
 *                      mode changes go through sysinfo, a privileged port).
 * Apps cannot use this call to touch another task or the global mode. */
static void sys_tune(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 id = (UINT32)f->rdi;
  UINT32 set = (UINT32)f->rsi;
  UINT32 value = (UINT32)f->rdx;
  int rc;

  if (t == NULL) {
    f->rax = (UINT64)SVC_EFAULT;
    return;
  }
  if (id == TUNE_ID_MODE) {
    if (set != 0u) {
      f->rax = (UINT64)SVC_EPERM;
      return;
    }
    f->rax = (UINT64)sched_perf_mode();
    return;
  }
  if (set == 0u) {
    UINT32 prio = 0, slice = 0;

    if (sched_tune_info(t->pid, &prio, &slice, NULL, NULL, NULL) != 0) {
      f->rax = (UINT64)SVC_ENOENT;
      return;
    }
    if (id == TUNE_ID_PRIO) {
      f->rax = (UINT64)prio;
    } else if (id == TUNE_ID_SLICE) {
      f->rax = (UINT64)slice;
    } else {
      f->rax = (UINT64)SVC_EINVAL;
    }
    return;
  }
  rc = sched_tune_apply(t->pid, id, value);
  if (rc == 0) {
    f->rax = 0;
  } else if (rc == -2) {
    f->rax = (UINT64)SVC_EINVAL;
  } else {
    f->rax = (UINT64)SVC_ENOENT;
  }
}

/* sandbox(flags) - permanently add restrictive policy bits to this task.
 * Forked children and threads inherit the bits; execve preserves them. */
static void sys_sandbox(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 req;

  if (t == NULL) {
    f->rax = SVC_EACCES;
    return;
  }
  req = (UINT32)f->rdi;
  if ((req & ~SANDBOX_POLICY_MASK) != 0u) {
    f->rax = SVC_EINVAL;
    return;
  }
  t->sandbox_flags |= req;
  f->rax = t->sandbox_flags;
}

/* SYS_PERM(op, b, c, d): unified runtime permissions.
 *   op 0 STATUS: write user_perm_status_t to b (c = sizeof).
 *   op 1 REQUEST: ask for b=mask with reason string (c,d); returns 0 when
 *     already granted, a positive prompt id when the dialog has to decide,
 *     or SVC_EACCES when denied.
 *   op 2 WAIT: wait for prompt b (c = timeout_ms) and return its outcome.
 *   op 3 POLL: dialog reads the oldest pending user_perm_prompt_t (CAP_PERM).
 *   op 4 DECIDE: dialog answers prompt b with decision c (CAP_PERM).
 *   op 5 LIST: enumerate remembered policy entries at index b (CAP_PERM).
 *   op 6 REVOKE: clear remembered/session permissions for app in b/c
 *     (CAP_PERM).
 *   op 7 PROMPT_STATE: query one prompt's state (CAP_PERM).
 * Any task may ask for its own permissions; polling, deciding, listing and
 * revoking are restricted to UID_CAP_PERM so an app cannot approve itself. */
static void sys_perm_call(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 op = (UINT32)f->rdi;
  UINT64 p1 = f->rsi;
  UINT64 p2 = f->rdx;
  UINT64 p3 = f->r10;
  uid_t uid;
  const uid_res_t *ur;
  const char *app;
  int rc;

  if (t == 0) {
    f->rax = (UINT64)SVC_EFAULT;
    return;
  }
  uid = (uid_t)t->uid;
  ur = uid_get(uid);
  app = (ur != 0) ? ur->name : "unknown";

  if (op == PERM_OP_STATUS) {
    user_perm_status_t st;

    if (p1 == 0u || p2 < (UINT64)sizeof(st)) {
      f->rax = (UINT64)SVC_EINVAL;
      return;
    }
    if (perm_status(uid, app, &st) != 0) {
      f->rax = (UINT64)SVC_EINVAL;
      return;
    }
    if (user_copy(t->cr3, p1, &st, sizeof(st), 1) != 0) {
      f->rax = (UINT64)SVC_EFAULT;
      return;
    }
    f->rax = 0;
    return;
  }
  if (op == PERM_OP_REQUEST) {
    char reason[PERM_REASON_MAX];
    UINT32 mask = (UINT32)p1;
    UINT32 id = 0u;

    if (p3 >= (UINT64)PERM_REASON_MAX) {
      f->rax = (UINT64)SVC_EINVAL;
      return;
    }
    memset(reason, 0, sizeof(reason));
    if (p3 > 0u) {
      if (p2 == 0u || user_copy(t->cr3, p2, reason, p3, 0) != 0) {
        f->rax = (UINT64)SVC_EFAULT;
        return;
      }
    }
    reason[PERM_REASON_MAX - 1u] = '\0';
    rc = perm_request(uid, app, mask, reason, &id);
    if (rc == PERM_REQ_PENDING || rc == PERM_REQ_PENDING_OLD) {
      perm_kick_dialog();
      f->rax = (UINT64)id;
    } else if (rc == PERM_REQ_OK) {
      f->rax = 0;
    } else if (rc == PERM_REQ_DENIED) {
      f->rax = (UINT64)(INT64)SVC_EACCES;
    } else {
      f->rax = (UINT64)(INT64)SVC_EINVAL;
    }
    return;
  }
  if (op == PERM_OP_WAIT) {
    UINT32 id = (UINT32)p1;
    UINT32 timeout_ms = (UINT32)p2;
    UINT64 ticks;
    UINT64 start;
    UINT64 next_kick = 200u;
    int st;

    if (timeout_ms == 0u) timeout_ms = 60000u;
    if (timeout_ms < 100u) timeout_ms = 100u;
    if (timeout_ms > 60000u) timeout_ms = 60000u;
    ticks = (UINT64)((timeout_ms + 9u) / 10u);
    start = sched_ticks();
    for (;;) {
      UINT64 elapsed;
      st = perm_prompt_state(id);
      if (st == (int)PERM_PROMPT_ALLOWED) {
        f->rax = 0;
        return;
      }
      if (st == (int)PERM_PROMPT_DENIED || st == (int)PERM_PROMPT_CANCELLED) {
        f->rax = (UINT64)(INT64)SVC_EACCES;
        return;
      }
      if (st < 0) {
        f->rax = (UINT64)(INT64)SVC_ENOENT;
        return;
      }
      elapsed = sched_ticks() - start;
      if (elapsed >= ticks) {
        (void)perm_prompt_cancel(id);
        f->rax = (UINT64)(INT64)SVC_ETIMEDOUT;
        return;
      }
      if (elapsed >= next_kick) {
        perm_kick_dialog();
        next_kick = elapsed + 200u;
      }
      sched_yield();
    }
  }
  if (op == PERM_OP_POLL) {
    user_perm_prompt_t p;

    if (uid != UID_KERNEL && uid_has(uid, UID_CAP_PERM) == 0) {
      f->rax = (UINT64)(INT64)SVC_EPERM;
      return;
    }
    if (p1 == 0u || p2 < (UINT64)sizeof(p)) {
      f->rax = (UINT64)SVC_EINVAL;
      return;
    }
    rc = perm_prompt_poll(&p);
    if (rc == 0) {
      f->rax = 0;
      return;
    }
    if (user_copy(t->cr3, p1, &p, sizeof(p), 1) != 0) {
      f->rax = (UINT64)SVC_EFAULT;
      return;
    }
    f->rax = 1;
    return;
  }
  if (op == PERM_OP_DECIDE) {
    if (uid != UID_KERNEL && uid_has(uid, UID_CAP_PERM) == 0) {
      f->rax = (UINT64)(INT64)SVC_EPERM;
      return;
    }
    rc = perm_decide((UINT32)p1, (UINT32)p2);
    if (rc == 0) f->rax = 0;
    else if (rc == -1) f->rax = (UINT64)(INT64)SVC_ENOENT;
    else f->rax = (UINT64)(INT64)SVC_EINVAL;
    return;
  }
  if (op == PERM_OP_LIST) {
    user_perm_entry_t e;

    if (uid != UID_KERNEL && uid_has(uid, UID_CAP_PERM) == 0) {
      f->rax = (UINT64)(INT64)SVC_EPERM;
      return;
    }
    if (p2 == 0u || p3 < (UINT64)sizeof(e)) {
      f->rax = (UINT64)SVC_EINVAL;
      return;
    }
    rc = perm_list_policy((UINT32)p1, &e);
    if (rc < 0) {
      f->rax = (UINT64)(INT64)SVC_EINVAL;
      return;
    }
    if (rc == 0) {
      f->rax = 0;
      return;
    }
    if (user_copy(t->cr3, p2, &e, sizeof(e), 1) != 0) {
      f->rax = (UINT64)SVC_EFAULT;
      return;
    }
    f->rax = 1;
    return;
  }
  if (op == PERM_OP_REVOKE) {
    char name[PERM_APP_MAX];

    if (uid != UID_KERNEL && uid_has(uid, UID_CAP_PERM) == 0) {
      f->rax = (UINT64)(INT64)SVC_EPERM;
      return;
    }
    if (p2 >= (UINT64)PERM_APP_MAX) {
      f->rax = (UINT64)(INT64)SVC_EINVAL;
      return;
    }
    memset(name, 0, sizeof(name));
    if (p2 > 0u) {
      if (p1 == 0u || user_copy(t->cr3, p1, name, p2, 0) != 0) {
        f->rax = (UINT64)SVC_EFAULT;
        return;
      }
    }
    name[PERM_APP_MAX - 1u] = '\0';
    rc = perm_revoke(name);
    if (rc < 0) f->rax = (UINT64)(INT64)SVC_EINVAL;
    else f->rax = (UINT64)(INT64)rc;
    return;
  }
  if (op == PERM_OP_PROMPT_STATE) {
    if (uid != UID_KERNEL && uid_has(uid, UID_CAP_PERM) == 0) {
      f->rax = (UINT64)(INT64)SVC_EPERM;
      return;
    }
    rc = perm_prompt_state((UINT32)p1);
    if (rc < 0) f->rax = (UINT64)(INT64)SVC_ENOENT;
    else f->rax = (UINT64)rc;
    return;
  }
  f->rax = (UINT64)(INT64)SVC_EINVAL;
}

static const sys_ent_t g_syscalls[] = {
    {SYS_YIELD, "yield", sys_yield_call},
    {SYS_WRITE, "write", sys_write},
    {SYS_GETPID, "getpid", sys_getpid},
    {SYS_IPC_SEND, "ipc_send", sys_ipc_send},
    {SYS_IPC_RECV, "ipc_recv", sys_ipc_recv},
    {SYS_IPC_LOOKUP, "ipc_lookup", sys_ipc_lookup},
    {SYS_IPC_STATS, "ipc_stats", sys_ipc_stats},
    {SYS_OPEN, "open", sys_fs_open},
    {SYS_READ, "read", sys_fs_read},
    {SYS_FWRITE, "fs_write", sys_fs_write},
    {SYS_CLOSE, "close", sys_fs_close},
    {SYS_STAT, "stat", sys_fs_stat},
    {SYS_OPENDIR, "opendir", sys_fs_opendir},
    {SYS_READDIR, "readdir", sys_fs_readdir},
    {SYS_MKDIR, "mkdir", sys_fs_mkdir},
    {SYS_UNLINK, "unlink", sys_fs_unlink},
    {SYS_RENAME, "rename", sys_fs_rename},
    {SYS_LINK, "link", sys_fs_link},
    {SYS_OPENAT, "openat", sys_fs_openat},
    {SYS_PREAD, "pread", sys_fs_pread},
    {SYS_PWRITE, "pwrite", sys_fs_pwrite},
    {SYS_FSYNC, "fsync", sys_fs_sync},
    {SYS_READV, "readv", sys_fs_readv},
    {SYS_WRITEV, "writev", sys_fs_writev},
    {SYS_FTRUNCATE, "ftruncate", sys_fs_ftruncate},
    {SYS_RMDIR, "rmdir", sys_fs_rmdir},
    {SYS_IOCTL, "ioctl", sys_fs_ioctl},
    {SYS_FSTAT, "fstat", sys_fs_fstat},
    {SYS_TRUNCATE, "truncate", sys_fs_truncate},
    {SYS_DUP, "dup", sys_fs_dup},
    {SYS_DUP2, "dup2", sys_fs_dup2},
    {SYS_FCNTL, "fcntl", sys_fs_fcntl},
    {SYS_HWCAP, "hwcap", sys_hwcap},
    {SYS_MOUNT, "mount", sys_fs_mount},
    {SYS_UMOUNT, "umount", sys_fs_umount},
    {SYS_MOUNTS, "mounts", sys_fs_mounts},
    {SYS_POWEROFF, "power_off", sys_power_off},
    {SYS_REBOOT, "power_reboot", sys_power_reboot},
    {SYS_SESSION, "session", sys_session},
    {SYS_SETUP, "setup", sys_setup},
    {SYS_EXIT, "exit", sys_exit_call},
    {SYS_WIN32, "win32", win32_syscall},
    {SYS_UPDATE, "update", sys_update_call},
    {SYS_HTTPS, "https", sys_https_call},
    {SYS_CONSOLE, "console", sys_console},
    {SYS_SLEEP, "sleep", sys_sleep_call},
    {SYS_PE32_EXEC, "pe32_exec", sys_pe32_exec},
#if CONFIG_NOVUS_DWM
    {SYS_VMEM_ALLOC, "vmem_alloc", dwm_sys_vmem_alloc},
    {SYS_VMEM_FREE, "vmem_free", dwm_sys_vmem_free},
    {SYS_VMEM_MAP, "vmem_map", dwm_sys_vmem_map},
    {SYS_VMEM_GRANT, "vmem_grant", dwm_sys_vmem_grant},
    {SYS_SURFACE_PRESENT, "surface_present", dwm_sys_surface_present},
    {SYS_WAIT_VSYNC, "wait_vsync", dwm_sys_wait_vsync},
    {SYS_SET_EXCLUSIVE, "set_exclusive", dwm_sys_set_exclusive},
    {SYS_SET_CURSOR, "set_cursor", dwm_sys_set_cursor},
    {SYS_DWM_QUERY, "dwm_query", dwm_sys_query},
    {SYS_SET_MODE, "set_mode", dwm_sys_set_mode},
    {SYS_GFX3D_DRAW, "gfx3d_draw", gfx3d_sys_draw},
    {SYS_GFX3D_QUERY, "gfx3d_query", gfx3d_sys_query},
#endif
    {SYS_NCGL, "ncgl", ncgl_sys_call},
    {SYS_TUNE, "tune", sys_tune},
    {SYS_NVGPU, "nvgpu", nvgpu_sys_call},
    {SYS_SANDBOX, "sandbox", sys_sandbox},
    {SYS_NETPROTO, "netproto", sys_netproto_call},
    {SYS_FTPD, "ftpd", sys_ftpd_call},
    {SYS_SMBD, "smbd", sys_smbd_call},
    {SYS_PERM, "perm", sys_perm_call},
    {SYS_DMESG, "dmesg", sys_dmesg},
    {SYS_LSEEK, "lseek", sys_fs_lseek},
    {SYS_PS, "ps", sys_ps},
    {SYS_MMAP, "mmap", sys_mmap},
    {SYS_MUNMAP, "munmap", sys_munmap},
    {SYS_FORK, "fork", sys_fork},
    {SYS_WAIT, "wait", sys_wait},
    {SYS_WAITPID, "waitpid", sys_waitpid},
    {SYS_KILL, "kill", sys_kill},
    {SYS_TGKILL, "tgkill", sys_tgkill},
    {SYS_SIGACTION, "sigaction", sys_sigaction},
    {SYS_SIGPROCMASK, "sigprocmask", sys_sigprocmask},
    {SYS_SIGPENDING, "sigpending", sys_sigpending},
    {SYS_CLONE, "clone", sys_clone},
    {SYS_EXECVE, "execve", sys_execve},
    {SYS_CLOCK_GETTIME, "clock_gettime", sys_clock_gettime},
    {SYS_GETTIMEOFDAY, "gettimeofday", sys_gettimeofday},
    {SYS_WORKRUN, "workrun", sys_workrun},
    {SYS_TZ, "tz", sys_tz},
    {SYS_LOCALTIME, "localtime", sys_localtime},
    {SYS_FONT_TABLE, "font_table", sys_font_table},
  {SYS_STATFS, "statfs", sys_fs_statfs},
};

/* Unknown numbers are reported once each and refused; a wrong ABI must be
 * visible in the log, not silently ignored. */
static UINT32 g_unknown_calls;
static UINT32 g_abi_denials;

/* Run one service operation on behalf of a caller.
 *
 * The operations read their arguments from the trap frame, so the frame is
 * built here: the service path and the trap path share one implementation
 * and one table, and there is no second copy of the argument convention to
 * drift. The result is what the operation left in the frame. */
INT64 svc_invoke(UINT32 op, UINT64 a, UINT64 b, UINT64 c, UINT64 d) {
  trap_frame_t f;
  UINT32       i;

  /* Unknown and deliberately reserved numbers are a dispatch error, not a
   * handler result: report them as ENOSYS so a wrong ABI is visible. */
  if (!svc_op_valid(op)) return (INT64)SVC_ENOSYS;
  memset(&f, 0, sizeof(f));
  f.rax = (UINT64)op;
  f.rdi = a;
  f.rsi = b;
  f.rdx = c;
  f.r10 = d;
  for (i = 0; i < sizeof(g_syscalls) / sizeof(g_syscalls[0]); i++) {
    if (g_syscalls[i].num == op) {
      g_syscalls[i].fn(&f);
      return (INT64)f.rax;
    }
  }
  return (INT64)SVC_ENOSYS;
}

static void syscall_dispatch(trap_frame_t *f) {
  UINT32 i;
  task_t *t = sched_current();

  /* A compatibility process is confined to its own gate: only SYS_WIN32 and
   * SYS_EXIT are reachable, so a PE image can never touch IPC, files, power
   * or the installer even if it learns the native syscall numbers. */
  if (t != NULL && (t->abi == TASK_ABI_WIN32 || t->abi == TASK_ABI_WOW32) &&
      (UINT32)f->rax != SYS_WIN32 && (UINT32)f->rax != SYS_EXIT) {
    if (g_abi_denials < 8u) {
      g_abi_denials++;
      klog_emit(KLOG_DEBUG, "[TRAP] win32 ABI denied syscall");
    }
    f->rax = (UINT64)SVC_EACCES;
    return;
  }

  /* Kernel-enforced sandbox policy for trap operations. The new SYS_SANDBOX
   * itself is never denied, so a child may tighten its own policy. */
  if (t != NULL &&
      svc_sandbox_denies(t->sandbox_flags, (UINT32)f->rax) != 0) {
    f->rax = (UINT64)SVC_EACCES;
    return;
  }

  /* The trap is the transport now. A service operation belongs to the
   * service port, where the caller's identity is known and its capability
   * can be checked; letting it through here would be an operation without
   * an owner. */
  if (svc_is_transport((UINT32)f->rax) == 0) {
    if (g_unknown_calls < 8u) {
      g_unknown_calls++;
      klog_emit(KLOG_DEBUG, "[TRAP] service operation on the trap path, refused");
    }
    f->rax = (UINT64)SVC_EINVAL;
    return;
  }

  /* This is the only place in the kernel that runs with a task's stack and
   * interrupts enabled, which is what a deferred S5 needs to flush a write
   * cache. It never returns once it starts servicing. */
  if (power_shutdown_pending()) {
    power_shutdown_service();
    return;
  }

  for (i = 0; i < sizeof(g_syscalls) / sizeof(g_syscalls[0]); i++) {
    if (g_syscalls[i].num == (UINT32)f->rax) {
      g_syscalls[i].fn(f);
      return;
    }
  }
  if (g_unknown_calls < 8u) {
    g_unknown_calls++;
    klog_emit(KLOG_DEBUG, "[TRAP] unknown syscall");
  }
  f->rax = (UINT64)SVC_ENOSYS;
}

/* Only the fixed exception name, vector and architectural error code are
 * public. Do not hand a raw trap frame to a sink.
 *
 * Returns 1 when the line was actually emitted: a user fault is rate limited,
 * and the caller uses this to keep the detail line on exactly the same budget
 * instead of letting it become a way around the limit. */
static int trap_log_exception(int user, UINT32 vector, UINT64 errcode) {
  static const char hex[] = "0123456789ABCDEF";
  static UINT32 user_faults;
  const char *prefix;
  const char *name = trap_name(vector);
  char fields[] = " vector=0x00000000 err=0x0000000000000000";
  char message[128];
  UINTN n, len;
  UINT32 i;

  if (user) {
    /* A process must not be able to flood public logs by repeatedly dying. */
    UINT32 count = __atomic_load_n(&user_faults, __ATOMIC_RELAXED);

    do {
      if (count >= 9u) return 0;
    } while (!__atomic_compare_exchange_n(&user_faults, &count, count + 1u,
                                           0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    if (count == 8u) {
      klog_emit(KLOG_WARN, "[TRAP] further user faults suppressed");
      return 0;
    }
  }

  for (i = 0u; i < 8u; i++) {
    fields[sizeof(" vector=0x") - 1u + i] = hex[(vector >> (28u - i * 4u)) & 0xFu];
  }
  for (i = 0u; i < 16u; i++) {
    fields[sizeof(fields) - 17u + i] = hex[(errcode >> (60u - i * 4u)) & 0xFu];
  }
  prefix = user ? "[TRAP] fault in user code: task terminated, kernel continues: "
                : "[TRAP] kernel fault: ";
  n = bounded_strlen(prefix, sizeof(message));
  len = bounded_strlen(name, sizeof(message) - n - sizeof(fields));
  memcpy(message, prefix, n);
  memcpy(message + n, name, len);
  memcpy(message + n + len, fields, sizeof(fields));
  klog_emit(user ? KLOG_WARN : KLOG_EMERG, message);
  return 1;
}

static void kernel_fault_stop(UINT32 vector, UINT64 errcode) {
  kpanic_mark_raised();
  trap_log_exception(0, vector, errcode);
  bsod_fault(vector, errcode);
}

_Static_assert(offsetof(trap_frame_t, r15) == 0 &&
               offsetof(trap_frame_t, rax) == 112 &&
               offsetof(trap_frame_t, vector) == 120 &&
               offsetof(trap_frame_t, errcode) == 128 &&
               offsetof(trap_frame_t, rip) == 136 &&
               offsetof(trap_frame_t, cs) == 144 &&
               offsetof(trap_frame_t, rflags) == 152 &&
               offsetof(trap_frame_t, rsp) == 160 &&
               offsetof(trap_frame_t, ss) == 168 &&
               sizeof(trap_frame_t) == 176, "trap.S frame layout");

static UINTN msg_lit(char *dst, UINTN n, const char *s) {
  while (*s != '\0') {
    dst[n++] = *s++;
  }
  return n;
}

static UINTN msg_hex64(char *dst, UINTN n, UINT64 v) {
  static const char hex[] = "0123456789ABCDEF";
  UINT32            i;

  for (i = 0u; i < 16u; i++) {
    dst[n++] = hex[(v >> (60u - i * 4u)) & 0xFu];
  }
  return n;
}

/* The task name is the loader's, and a task that died half way through a name
 * copy may not have a terminator: the bound is the field, not strlen(). */
static UINTN msg_task(char *dst, UINTN n, const task_t *t) {
  UINT32 i;

  if (t == NULL) {
    return msg_lit(dst, n, "?");
  }
  for (i = 0u; i + 1u < sizeof(t->name) && t->name[i] != '\0'; i++) {
    UINT8 c = (UINT8)t->name[i];

    dst[n++] = (c < 0x20u || c > 0x7eu) ? '?' : (char)c;
  }
  return n;
}

/* The headline line says a task died and names the vector; on its own that is
 * not enough to act on. CR2 and RIP are what turn "a client crashed" into a
 * line someone can look up, and the task name says which client it was - every
 * task carries the name the loader gave it. The line shares the flood guard
 * with the headline (it is only printed when the headline was), so a task that
 * keeps dying cannot fill the public log with it. */
static void trap_log_user_detail(const task_t *t, UINT64 cr2, UINT64 rip,
                                 int have_cr2) {
  char  message[128];
  UINTN n = 0;

  n = msg_lit(message, n, "  task=");
  n = msg_task(message, n, t);
  n = msg_lit(message, n, " rip=0x");
  n = msg_hex64(message, n, rip);
  if (have_cr2 != 0) {
    n = msg_lit(message, n, " cr2=0x");
    n = msg_hex64(message, n, cr2);
  }
  message[n] = '\0';
  klog_emit(KLOG_WARN, message);
}

/* A task that was loaded in order to fault (the NX probe): the fault is the
 * result, not a crash. Saying so at info level is the difference between a
 * boot log that reads "NX is enforced" and one that opens with "task
 * terminated, kernel continues" on every healthy boot. */
static void trap_log_expected_fault(const task_t *t, UINT64 cr2) {
  char  message[128];
  UINTN n = 0;

  n = msg_lit(message, n, "  ");
  n = msg_task(message, n, t);
  n = msg_lit(message, n, ": NX enforced - the probe page is present, user "
                           "accessible and not executable (cr2=0x");
  n = msg_hex64(message, n, cr2);
  n = msg_lit(message, n, ")");
  message[n] = '\0';
  klog_emit(KLOG_INFO, message);
}

static void trap_exception(trap_frame_t *f) {
  if ((f->cs & 3u) == 3u) {
    UINT64 cr2 = 0u;
    int    have_cr2 = 0;
    task_t *t = sched_current();

    if (f->vector == 14u) {
      __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
      have_cr2 = 1;
      /* A signal handler returns to an intentionally unmapped address.
       * That fault restores the interrupted frame and is not a crash. */
      if (t != NULL && signal_trampoline_fault(&t->sig, f, cr2)) {
        return;
      }
    }
    /* A task the loader marked as loaded-in-order-to-fault: its fault is the
     * measurement. Only an instruction fetch from a present page counts
     * (errcode P=1, I/D=1) - anything else is a real crash and still gets
     * reported as one. The flag is cleared first so a task that somehow
     * faults twice is not forgiven twice. */
    if (have_cr2 != 0 && t != NULL && t->expect_fault != 0u &&
        (f->errcode & 0x11u) == 0x11u) {
      t->expect_fault = 0u;
      trap_log_expected_fault(t, cr2);
      sched_exit_current(0);
      return;
    }
    /* The detail rides on the headline's own budget: a task that dies nine
     * times has already been cut off, and the second line must not become a
     * way around that limit. */
    if (trap_log_exception(1, (UINT32)f->vector, f->errcode)) {
      trap_log_user_detail(t, cr2, f->rip, have_cr2);
    }
    sched_exit_current(-1);
    return;
  }

  kernel_fault_stop((UINT32)f->vector, f->errcode);
}

UINT64 trap_dispatch(trap_frame_t *f) {
#if CONFIG_NOVUS_SMEP_SMAP
  /* IDT entry preserves AC in the live flags. The saved user flags stay
   * intact for iret, but kernel dispatch always starts with AC clear. */
  cpu_clear_ac();
#endif
  if (f->vector == IDT_SYSCALL_MARK) {
    syscall_dispatch(f);
  } else if (f->vector == IDT_WOW32_MARK) {
    wow32_syscall(f);
  } else if (f->vector == IDT_TIMER_VECTOR) {
    /* Retire the LAPIC timer interrupt before running tick work; the
     * timer branch then shares the ordinary frame-return scheduler path.
     * The saved frame remains the continuation selected for interrupt return.
     * The context guard is what tells the work queue not to run here: an
     * interrupt handler must not block. */
    irqctx_enter();
    lapic_write(lapic_base(), LAPIC_EOI, 0);
    sched_tick();
    irqctx_leave();
  } else if (f->vector >= IRQ_FIRST_VECTOR && f->vector <= IRQ_SPURIOUS_VECTOR) {
    /* Device IRQ dispatch performs its own EOI and preserves this frame.
     * A scheduling decision is therefore left to a later timer or syscall
     * path rather than switching directly from this branch. */
    irqctx_enter();
    irq_dispatch((UINT32)f->vector);
    irqctx_leave();
    return (UINT64)(UINTN)f;
  } else {
    irqctx_enter();
    trap_exception(f);
    irqctx_leave();
  }
  return sched_switch_frame((UINT64)(UINTN)f);
}
