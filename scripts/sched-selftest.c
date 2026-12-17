#include <stdio.h>
#include <stdlib.h>

/* mingw's <stdio.h> defines SYS_OPEN; kernel/svc.h uses the same name for the
 * open syscall number, and the scheduler includes it. The C library's macro
 * is not used here. */
#undef SYS_OPEN

#include "../kernel/sched.c"

void kputs(const char *text) { fputs(text, stdout); }

/* Stand-ins for the parts of the kernel the scheduler references but the host
 * harness does not model. Without them this test never linked, so it has never
 * run anywhere — it has been sitting in scripts/ dead since it was written.
 *
 * Every stub here is either a hardware write (LAPIC, CR3, TSS, GDT/IDT setup),
 * a bookkeeping call (counters, uid table, IPC stats) or a service hook that
 * the scheduler calls but sched_selftest() does not depend on. Anything that
 * would change the outcome of the self test is deliberately fatal. */
void kputs_hex(UINT64 v) { printf("%llx", (unsigned long long)v); }

typedef struct { unsigned char zero[64]; } sched_stub_res_t;

static sched_stub_res_t g_res_zero;
static UINT64 g_lapic_base;

void sched_enter(UINT64 frame) {
  (void)frame;
  fputs("[SCHED-TEST] sched_enter() reached on the host: first task never ran\n",
        stderr);
  exit(2);
}

void gdt_init(void) {}
void idt_init(void) {}
void tss_set_rsp0(UINT64 rsp0) { (void)rsp0; }
void vm_switch_cr3(UINT64 cr3) { (void)cr3; }
UINT64 mm_kernel_cr3(void) { return 0; }
UINT64 virt_to_phys(const void *v) { return (UINT64)(unsigned long long)v; }

UINT64 lapic_base(void) { return g_lapic_base; }
void lapic_write(UINT64 base, UINT32 offset, UINT32 value) {
  g_lapic_base = base;
  (void)offset;
  (void)value;
}
UINT32 lapic_timer_calibrate(UINT64 mmap, UINT64 size, UINT64 stride) {
  (void)mmap;
  (void)size;
  (void)stride;
  return 100000u;
}

UINT64 pmm_free_count(void) { return 4096u; }
UINT32 vm_space_pages(vm_space_t *sp) { (void)sp; return 0u; }
UINT32 vm_space_free(vm_space_t *sp) { (void)sp; return 0u; }
int vm_space_clone(vm_space_t *out, vm_space_t *source) {
  (void)out;
  (void)source;
  return -1;
}

int nuc_create_idle(void) { return -1; }
int apps_service_deferred(void) { return 0; }
void nd_demo_tick(void) {}
void bsod_hotkey_tick(void) {}
void power_shutdown_tick(void) {}
void usb_housekeeping(void) {}
void usblog_flush(int force) { (void)force; }
void serial_trickle_tick(void) {}
int serial_is_quiet(void) { return 0; }
void blkdev_idle_sweep(int irq_context) { (void)irq_context; }
int kpanic_raised(void) { return 0; }

void ipc_owner_exit(UINT64 pid) { (void)pid; }
int ipc_task_attach(UINT64 pid) { (void)pid; return 0; }
const ipc_stats_t *ipc_stats(void) { return (const ipc_stats_t *)&g_res_zero; }
void ipc_dump_ports(void) {}

uid_t uid_alloc(const char *name, UINT32 caps, UINT32 mem_pages_max) {
  (void)name;
  (void)caps;
  (void)mem_pages_max;
  return (uid_t)1;
}
void uid_release(uid_t uid) { (void)uid; }
void uid_bind_pid(uid_t uid, UINT64 pid) { (void)uid; (void)pid; }
const uid_res_t *uid_get(uid_t uid) {
  (void)uid;
  return (const uid_res_t *)&g_res_zero;
}

/* Referenced only by address (the IDT entry for the syscall gate). */
void syscall_entry(void) {}
UINT64 sys_kernel_rsp;

/* The process/clock/work-queue additions (acceptance 2.3) pull in a few
 * more kernel services. None of them is exercised by the slice-weighting
 * check this harness runs, so they get inert stand-ins that keep the link
 * honest without pretending to model a filesystem or a clock. */
void signal_reset(signal_state_t *st) { (void)st; }
int  signal_deliver(signal_state_t *st, trap_frame_t *f, UINT64 cr3,
                    UINT32 *sig_out) {
  (void)st; (void)f; (void)cr3; (void)sig_out;
  return 0;
}
UINT64 clock_monotonic_ns(void) { return 0u; }
int    clock_refresh_realtime(void) { return 0; }
int    workqueue_push(work_fn_t fn, void *arg, const char *name) {
  (void)fn; (void)arg; (void)name;
  return 0;
}
UINT32 workqueue_run(UINT32 max_items) { (void)max_items; return 0u; }
vfs_fs_t *vfs_root(void) { return NULL; }
UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs; (void)path;
  return 0u;
}
int nuc_exec_image(const UINT8 *img, UINT64 size, const char *name,
                   vm_space_t *sp, UINT64 *entry, UINT64 *rsp) {
  (void)img; (void)size; (void)name; (void)sp; (void)entry; (void)rsp;
  return -1;
}
int user_copy(UINT64 cr3, UINT64 va, void *buf, UINT64 len, int to_user) {
  (void)cr3; (void)va; (void)buf; (void)len; (void)to_user;
  return -1;
}

int main(void) {
  return sched_selftest() ? 0 : 1;
}
