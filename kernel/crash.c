/**
 * Novus OS - user crash capture ring, log formatting and SYS_CRASH queries.
 * See kernel/crash.h.
 */

#include "kernel.h"
#include "crash.h"
#include "irq.h"
#include "klog.h"
#include "workqueue.h"

static crash_record_t g_ring[CRASH_RING_MAX];
static UINT64 g_total;
static UINT32 g_klog_lines;
static int    g_work_queued;
static int    g_retry;

static void crash_work(void *arg) {
  UINT64 flags;

  (void)arg;
  flags = irq_save();
  g_work_queued = 0;
  irq_restore(flags);
  crash_store_flush();
}

void crash_init(void) {
  UINT64 flags = irq_save();

  memset(g_ring, 0, sizeof(g_ring));
  g_total = 0u;
  g_klog_lines = 0u;
  g_work_queued = 0;
  g_retry = 0;
  irq_restore(flags);
}

const char *crash_signal_name(UINT32 sig) {
  switch (sig) {
    case SIGHUP:  return "SIGHUP";
    case SIGINT:  return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGILL:  return "SIGILL";
    case SIGTRAP: return "SIGTRAP";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGUSR1: return "SIGUSR1";
    case SIGSEGV: return "SIGSEGV";
    case SIGUSR2: return "SIGUSR2";
    case SIGPIPE: return "SIGPIPE";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGCHLD: return "SIGCHLD";
    case SIGCONT: return "SIGCONT";
    case SIGSTOP: return "SIGSTOP";
    case SIGWINCH: return "SIGWINCH";
    default:      return "UNKNOWN";
  }
}

const char *crash_vector_name(UINT32 vector) {
  switch (vector) {
    case 0u:  return "#DE divide error";
    case 1u:  return "#DB debug";
    case 3u:  return "#BP breakpoint";
    case 4u:  return "#OF overflow";
    case 6u:  return "#UD invalid opcode";
    case 7u:  return "#NM device not available";
    case 12u: return "#SS stack-segment fault";
    case 13u: return "#GP general protection";
    case 14u: return "#PF page fault";
    case 16u: return "#MF x87 floating-point";
    case 17u: return "#AC alignment check";
    case 18u: return "#MC machine check";
    case 19u: return "#XM SIMD floating-point";
    case 21u: return "#CP control protection";
    default:  return "CPU exception";
  }
}

int crash_is_crash_signal(UINT32 sig) {
  return signal_is_crash_signal(sig);
}

int crash_format_path(UINT64 seq, char *buf, UINT32 cap) {
  static const char prefix[] = "/Novus/logs/crash/crash-";
  static const char suffix[] = ".log";
  char digits[24];
  UINT32 n = 0u, pad, total, i;
  UINT64 v = seq;

  if (buf == NULL || cap == 0u) {
    return 0;
  }
  do {
    digits[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && n < sizeof(digits));
  pad = n < 6u ? 6u - n : 0u;
  total = (UINT32)(sizeof(prefix) - 1u) + pad + n + (UINT32)(sizeof(suffix) - 1u);
  if (total + 1u > cap) {
    buf[0] = '\0';
    return 0;
  }
  i = 0u;
  {
    const char *p = prefix;
    while (*p != '\0') buf[i++] = *p++;
  }
  while (pad-- != 0u) buf[i++] = '0';
  while (n != 0u) buf[i++] = digits[--n];
  {
    const char *p = suffix;
    while (*p != '\0') buf[i++] = *p++;
  }
  buf[i] = '\0';
  return (int)i;
}

typedef struct {
  char  *buf;
  UINT32 cap;
  UINT32 n;
  int    overflow;
} fmt_buf_t;

static void fb_ch(fmt_buf_t *b, char c) {
  if (!b->overflow) {
    if (b->n + 1u < b->cap) {
      b->buf[b->n] = c;
    } else {
      b->overflow = 1;
    }
  }
  b->n++;
}

static void fb_s(fmt_buf_t *b, const char *s) {
  if (s == NULL) s = "?";
  while (*s != '\0') fb_ch(b, *s++);
}

static void fb_u64(fmt_buf_t *b, UINT64 v) {
  char tmp[24];
  UINT32 n = 0u;

  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && n < sizeof(tmp));
  while (n != 0u) fb_ch(b, tmp[--n]);
}

static void fb_hex64(fmt_buf_t *b, UINT64 v) {
  static const char hex[] = "0123456789ABCDEF";
  fb_s(b, "0x");
  for (UINT32 i = 0u; i < 16u; i++) {
    fb_ch(b, hex[(v >> (60u - i * 4u)) & 0xFu]);
  }
}

static void fb_name(fmt_buf_t *b, const char *name, UINT32 max) {
  UINT32 i = 0u;

  for (; i < max && name[i] != '\0'; i++) {
    UINT8 c = (UINT8)name[i];
    fb_ch(b, (c >= 0x20u && c <= 0x7eu) ? (char)c : '?');
  }
  if (i == 0u) fb_ch(b, '?');
}

UINT32 crash_format_log(const crash_record_t *rec, char *buf, UINT32 cap) {
  fmt_buf_t b;
  int is_exc;

  if (rec == NULL || buf == NULL || cap == 0u) {
    return 0u;
  }
  b.buf = buf;
  b.cap = cap;
  b.n = 0u;
  b.overflow = 0;
  is_exc = rec->kind == CRASH_KIND_EXCEPTION;

  fb_s(&b, "Novus OS crash report\r\n");
  fb_s(&b, "=====================\r\n");
  fb_s(&b, "Record: #"); fb_u64(&b, rec->seq);
  fb_s(&b, "  kind: "); fb_s(&b, is_exc ? "user exception" : "fatal signal");
  fb_s(&b, "  uptime_ms: "); fb_u64(&b, rec->uptime_ms);
  fb_s(&b, "\r\nProcess: name="); fb_name(&b, rec->name, CRASH_NAME_MAX);
  fb_s(&b, " pid="); fb_u64(&b, rec->pid);
  fb_s(&b, " tid="); fb_u64(&b, rec->tid);
  fb_s(&b, " ppid="); fb_u64(&b, rec->ppid);
  fb_s(&b, " uid="); fb_u64(&b, rec->uid);
  fb_s(&b, "\r\nFatal signal: "); fb_s(&b, crash_signal_name(rec->signal));
  fb_s(&b, " ("); fb_u64(&b, rec->signal); fb_s(&b, ")\r\n");
  if (is_exc) {
    fb_s(&b, "Exception: vector="); fb_u64(&b, rec->vector);
    fb_s(&b, " ("); fb_s(&b, crash_vector_name(rec->vector));
    fb_s(&b, ") errcode="); fb_hex64(&b, rec->errcode);
    fb_s(&b, "\r\nFault address (CR2): "); fb_hex64(&b, rec->cr2);
    fb_s(&b, "\r\n");
  } else {
    fb_s(&b, "Raised by signal delivery (no CPU exception frame)\r\n");
  }
  fb_s(&b, "Registers:\r\n");
  fb_s(&b, "  RIP="); fb_hex64(&b, rec->rip);
  fb_s(&b, "  RSP="); fb_hex64(&b, rec->rsp);
  fb_s(&b, "  RFLAGS="); fb_hex64(&b, rec->rflags); fb_s(&b, "\r\n");
  fb_s(&b, "  RAX="); fb_hex64(&b, rec->rax);
  fb_s(&b, "  RBX="); fb_hex64(&b, rec->rbx);
  fb_s(&b, "  RCX="); fb_hex64(&b, rec->rcx);
  fb_s(&b, "  RDX="); fb_hex64(&b, rec->rdx); fb_s(&b, "\r\n");
  fb_s(&b, "  RSI="); fb_hex64(&b, rec->rsi);
  fb_s(&b, "  RDI="); fb_hex64(&b, rec->rdi);
  fb_s(&b, "  RBP="); fb_hex64(&b, rec->rbp);
  fb_s(&b, "  R8 ="); fb_hex64(&b, rec->r8); fb_s(&b, "\r\n");
  fb_s(&b, "  R9 ="); fb_hex64(&b, rec->r9);
  fb_s(&b, "  R10="); fb_hex64(&b, rec->r10);
  fb_s(&b, "  R11="); fb_hex64(&b, rec->r11);
  fb_s(&b, "  R12="); fb_hex64(&b, rec->r12); fb_s(&b, "\r\n");
  fb_s(&b, "  R13="); fb_hex64(&b, rec->r13);
  fb_s(&b, "  R14="); fb_hex64(&b, rec->r14);
  fb_s(&b, "  R15="); fb_hex64(&b, rec->r15); fb_s(&b, "\r\n");
  fb_s(&b, "Log file: ");
  if (rec->log_path[0] != '\0') {
    fb_name(&b, rec->log_path, CRASH_PATH_MAX);
  } else {
    fb_s(&b, "(not assigned)");
  }
  fb_s(&b, "\r\nNote: file-level crash record; no physical memory dump was taken.\r\n");
  if (b.overflow) {
    buf[0] = '\0';
    return 0u;
  }
  buf[b.n] = '\0';
  return b.n;
}

static void copy_task_name(crash_record_t *rec, const task_t *t) {
  UINT32 i = 0u;

  if (t == NULL) {
    memcpy(rec->name, "unknown", 8u);
    return;
  }
  for (; i + 1u < CRASH_NAME_MAX && t->name[i] != '\0'; i++) {
    UINT8 c = (UINT8)t->name[i];
    rec->name[i] = (c >= 0x20u && c <= 0x7eu) ? (char)c : '?';
  }
  rec->name[i] = '\0';
  if (i == 0u) {
    memcpy(rec->name, "unknown", 8u);
  }
}

static void capture_common(const task_t *t, const trap_frame_t *f, UINT32 sig,
                           UINT32 kind, UINT32 vector, UINT64 errcode,
                           UINT64 cr2, int have_cr2) {
  crash_record_t rec;
  UINT64 flags;
  int push = 0;
  int log_line = 0;
  UINT64 seq;
  UINT32 slot;

  memset(&rec, 0, sizeof(rec));
  rec.magic = CRASH_RECORD_MAGIC;
  rec.version = CRASH_RECORD_VERSION;
  rec.kind = (UINT16)kind;
  rec.signal = sig;
  rec.vector = vector;
  rec.errcode = errcode;
  rec.cr2 = have_cr2 != 0 ? cr2 : 0u;
  rec.log_state = CRASH_LOG_PENDING;
  rec.uptime_ms = sched_ticks() * 10u; /* 100 Hz tick */
  if (t != NULL) {
    rec.pid = t->pid;
    rec.tid = t->tid;
    rec.ppid = t->ppid;
    rec.uid = t->uid;
  }
  copy_task_name(&rec, t);
  if (f != NULL) {
    rec.rip = f->rip;
    rec.rsp = f->rsp;
    rec.rflags = f->rflags;
    rec.rax = f->rax;
    rec.rbx = f->rbx;
    rec.rcx = f->rcx;
    rec.rdx = f->rdx;
    rec.rsi = f->rsi;
    rec.rdi = f->rdi;
    rec.rbp = f->rbp;
    rec.r8 = f->r8;
    rec.r9 = f->r9;
    rec.r10 = f->r10;
    rec.r11 = f->r11;
    rec.r12 = f->r12;
    rec.r13 = f->r13;
    rec.r14 = f->r14;
    rec.r15 = f->r15;
  }

  flags = irq_save();
  g_total++;
  seq = g_total;
  rec.seq = seq;
  (void)crash_format_path(seq, rec.log_path, sizeof(rec.log_path));
  slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
  g_ring[slot] = rec;
  if (!g_work_queued) {
    g_work_queued = 1;
    push = 1;
  }
  if (g_klog_lines < 8u) {
    g_klog_lines++;
    log_line = 1;
  }
  irq_restore(flags);

  if (log_line != 0) {
    klog_emit(KLOG_WARN, kind == CRASH_KIND_EXCEPTION
        ? "[CRASH] user exception captured; crash log queued"
        : "[CRASH] fatal user signal captured; crash log queued");
  }
  if (push != 0) {
    if (workqueue_push(crash_work, NULL, "crashlog") != 0) {
      flags = irq_save();
      g_work_queued = 0;
      g_retry = 1;
      irq_restore(flags);
    }
  }
}

void crash_capture_exception(const task_t *t, const trap_frame_t *f,
                             UINT32 sig, UINT32 vector, UINT64 errcode,
                             UINT64 cr2, int have_cr2) {
  capture_common(t, f, sig, CRASH_KIND_EXCEPTION, vector, errcode, cr2,
                 have_cr2);
}

void crash_capture_signal(const task_t *t, const trap_frame_t *f, UINT32 sig) {
  capture_common(t, f, sig, CRASH_KIND_SIGNAL, 0u, 0u, 0u, 0);
}

int crash_last(crash_record_t *out) {
  return crash_get(0u, out);
}

int crash_get(UINT32 index_from_newest, crash_record_t *out) {
  UINT64 flags;
  UINT32 valid;
  UINT64 seq;
  UINT32 slot;
  int rc = -1;

  if (out == NULL) {
    return -1;
  }
  flags = irq_save();
  valid = g_total < CRASH_RING_MAX ? (UINT32)g_total : CRASH_RING_MAX;
  if (index_from_newest < valid) {
    seq = g_total - index_from_newest;
    slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
    if (g_ring[slot].seq == seq) {
      *out = g_ring[slot];
      rc = 0;
    }
  }
  irq_restore(flags);
  return rc;
}

void crash_stats(crash_stats_t *out) {
  UINT64 flags;
  UINT32 valid, ok = 0u;
  crash_record_t last;

  if (out == NULL) {
    return;
  }
  memset(out, 0, sizeof(*out));
  out->version = 1u;
  flags = irq_save();
  valid = g_total < CRASH_RING_MAX ? (UINT32)g_total : CRASH_RING_MAX;
  for (UINT32 i = 0u; i < valid; i++) {
    UINT64 seq = g_total - i;
    UINT32 slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
    if (g_ring[slot].seq == seq && g_ring[slot].log_state == CRASH_LOG_WRITTEN) {
      ok++;
    }
  }
  out->count = (UINT32)g_total;
  out->ring_count = valid;
  out->log_ok_count = ok;
  out->dropped = g_total > CRASH_RING_MAX ? g_total - CRASH_RING_MAX : 0u;
  if (valid != 0u) {
    UINT32 slot = (UINT32)((g_total - 1u) % CRASH_RING_MAX);
    last = g_ring[slot];
    out->last_seq = last.seq;
    out->last_signal = last.signal;
    out->last_pid = (UINT32)last.pid;
    out->last_log_state = last.log_state;
    out->last_log_bytes = last.log_bytes;
  }
  irq_restore(flags);
}

int crash_take_pending(crash_record_t *out) {
  UINT64 flags;
  UINT32 valid;
  UINT64 best_seq = 0u;
  int found = 0;

  if (out == NULL) {
    return 0;
  }
  flags = irq_save();
  valid = g_total < CRASH_RING_MAX ? (UINT32)g_total : CRASH_RING_MAX;
  for (UINT32 i = 0u; i < valid; i++) {
    UINT64 seq = (g_total - valid + 1u) + i; /* oldest -> newest */
    UINT32 slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
    if (g_ring[slot].seq == seq && g_ring[slot].log_state == CRASH_LOG_PENDING) {
      if (!found || seq < best_seq) {
        best_seq = seq;
        *out = g_ring[slot];
        found = 1;
      }
    }
  }
  irq_restore(flags);
  return found;
}

void crash_mark_log(UINT64 seq, UINT32 state, UINT32 bytes) {
  UINT64 flags;
  UINT32 slot;

  if (seq == 0u) {
    return;
  }
  flags = irq_save();
  slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
  if (g_ring[slot].seq == seq) {
    g_ring[slot].log_state = state;
    g_ring[slot].log_bytes = state == CRASH_LOG_WRITTEN ? bytes : 0u;
  }
  irq_restore(flags);
}

int crash_has_pending(void) {
  UINT64 flags;
  UINT32 valid;
  int found = 0;

  flags = irq_save();
  valid = g_total < CRASH_RING_MAX ? (UINT32)g_total : CRASH_RING_MAX;
  for (UINT32 i = 0u; i < valid; i++) {
    UINT64 seq = g_total - i;
    UINT32 slot = (UINT32)((seq - 1u) % CRASH_RING_MAX);
    if (g_ring[slot].seq == seq && g_ring[slot].log_state == CRASH_LOG_PENDING) {
      found = 1;
      break;
    }
  }
  irq_restore(flags);
  return found;
}

void crash_service(void) {
  UINT64 flags;
  int need;

  flags = irq_save();
  need = !g_work_queued && (g_retry || crash_has_pending());
  if (need) {
    g_work_queued = 1;
  }
  irq_restore(flags);
  if (!need) {
    return;
  }
  if (workqueue_push(crash_work, NULL, "crashlog") != 0) {
    flags = irq_save();
    g_work_queued = 0;
    g_retry = 1;
    irq_restore(flags);
  } else {
    flags = irq_save();
    g_retry = 0;
    irq_restore(flags);
  }
}
