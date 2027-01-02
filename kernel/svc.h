/**
 * Novus OS - the single service entry.
 *
 * Applications used to reach the kernel through a numbered syscall table:
 * forty-odd numbers, each with its own trap frame, each with its own
 * argument convention. The table is now the service operation table, and
 * the trap is only the transport underneath it: an application sends a
 * request to the "svc" port and the kernel answers in the caller's own
 * memory.
 *
 * What that buys:
 *
 * - One entry instead of forty. A new operation is one row in one table.
 * - Every request carries an identity. The service layer looks up the
 *   caller's UID and checks the capability the operation belongs to before
 *   it runs, so "only the installer may write disks" is enforced by the
 *   kernel instead of being a number the installer happens to know.
 * - The result travels in the caller's memory, exactly like a syscall
 *   wrote it into the caller's buffers. Nothing lands in the caller's
 *   inbox, so the window events queued there are never in the way.
 *
 * The transport itself (yield, sleep, exit and the IPC send/receive that
 * carries the request) still uses the trap; that is the one instruction
 * an application cannot do without.
 */

#ifndef NOVUS_SVC_H
#define NOVUS_SVC_H

#include "uefi.h"
#include "errno.h"
#include "svc_validate.h"

/* One dense row per operation number lives in svc.c. The numbers below are
 * indices into that row, so 1..SVC_OP_MAX is a closed range: a number that
 * is not an operation has an explicit reserved row rather than being a hole
 * the dispatcher might mistake for a valid one. */
#define SVC_OP_MAX 92u

/* Argument ceilings shared by the FS handlers and the service validator.
 * They used to be private #defines in trap.c; keeping them here makes the
 * registry's max_len fields and the handlers read the same source. */
#define FS_PATH_MAX 256u
#define FS_IO_MAX   4096u
#define HWCAP_SNAPSHOT_CAP 24576u
#define FS_IOV_MAX  16u
#define FS_DIRENT_BYTES 68u
#define FS_STAT_BYTES   16u

/* Service operation numbers. These are the numbers the applications used
 * as syscall numbers; the transport they travel on changed, the numbers
 * did not. */
#define SYS_YIELD       1u
#define SYS_WRITE       2u
#define SYS_GETPID      3u
#define SYS_IPC_SEND    4u
#define SYS_IPC_RECV    5u
#define SYS_IPC_LOOKUP  6u
#define SYS_IPC_STATS   7u
#define SYS_OPEN        8u
#define SYS_READ        9u
#define SYS_FWRITE      10u
#define SYS_CLOSE       11u
#define SYS_STAT        12u
#define SYS_OPENDIR     13u
#define SYS_READDIR     14u
#define SYS_MKDIR       15u
#define SYS_POWEROFF    16u
#define SYS_REBOOT      17u
#define SYS_SESSION     18u
#define SYS_SETUP       19u
#define SYS_UNLINK      20u
#define SYS_RENAME      21u
#define SYS_MOUNT       22u
#define SYS_UMOUNT      23u
#define SYS_MOUNTS      24u
#define SYS_UPDATE      25u /* update service control ABI */
#define SYS_HTTPS       26u /* https client control ABI  */
#define SYS_CONSOLE     27u /* serial console read/write  */
#define SYS_VMEM_ALLOC       28u
#define SYS_VMEM_FREE        29u
#define SYS_VMEM_MAP         30u
#define SYS_VMEM_GRANT       31u
#define SYS_SURFACE_PRESENT  32u
#define SYS_WAIT_VSYNC       33u
#define SYS_SET_EXCLUSIVE    34u
#define SYS_SET_CURSOR       35u
#define SYS_DWM_QUERY        36u
#define SYS_SET_MODE         37u
#define SYS_SLEEP            38u /* park the caller for N timer ticks */
#define SYS_WIN32            40u /* the compatibility gate */
#define SYS_PE32_EXEC        41u /* run a PE32 image from the VFS */
/* 38 was also the 3D draw call, which made the draw unreachable: the
 * dispatcher found the sleep first. The 3D calls moved to 42 and 43. */
#define SYS_GFX3D_DRAW       42u
#define SYS_GFX3D_QUERY      43u
/* Diagnostics published here instead of living as private numbers in
 * trap.c: they all require UID_CAP_DIAG. */
#define SYS_DMESG            61u /* read the kernel log ring            */
#define SYS_LSEEK            62u /* seek an open file                   */
#define SYS_PS               63u /* list processes                      */
#define SYS_MMAP             64u
#define SYS_MUNMAP           65u
#define SYS_FORK             66u
#define SYS_WAIT             67u
#define SYS_TZ               68u
#define SYS_LOCALTIME        69u
/* Fill 256 u16 glyph advances (codepoints 0..255) from the active face. */
#define SYS_FONT_TABLE       70u
/* Total/free bytes of the volume holding a path; see user_space_t. */
#define SYS_STATFS           71u
#define SYS_READV            72u
#define SYS_WRITEV           73u
#define SYS_FTRUNCATE        74u
#define SYS_RMDIR            75u
#define SYS_IOCTL            76u
#define SYS_FSTAT            77u
#define SYS_TRUNCATE         78u
#define SYS_DUP              79u
#define SYS_DUP2             80u
#define SYS_FCNTL            81u
#define SYS_HWCAP            82u
#define SYS_NCGL             83u /* NCOpenGL CPU renderer call gateway */
#define SYS_TUNE             89u /* self low-level tuning: priority/slice */
#define SYS_NVGPU            84u /* NVGPU / RTX 5070 compatibility gateway */
#define SYS_SANDBOX          85u /* add restrictive sandbox policy bits */
#define SYS_NETPROTO         86u /* generic TCP/UDP application protocol I/O */
#define SYS_FTPD             87u /* built-in FTP server control/status */
#define SYS_SMBD             88u /* built-in SMB2 server control/status */
#define SYS_SVCMGR           90u /* self-hosted service manager control/status */
#define SYS_SYMLINK          91u /* create a symbolic link (target, linkpath) */
#define SYS_READLINK         92u /* read a symbolic link's target bytes      */
#define SYS_EXIT             60u

/* Sandbox policy bits for SYS_SANDBOX. A task may only add bits, never clear
 * them; fork/clone inherit them and execve keeps them. */
#define SANDBOX_DENY_WRITE   0x01u
#define SANDBOX_DENY_NET     0x02u
#define SANDBOX_DENY_EXEC    0x04u
#define SANDBOX_POLICY_MASK  0x07u

/* Numbers 44..59 were reserved while the diagnostics moved to 61 and the
 * process, clock and filesystem gaps of acceptance sections 2.3, 2.4 and
 * 2.5 were still open. They are now in use. */
#define SYS_KILL             44u /* raise a signal at a process           */
#define SYS_TGKILL           45u /* raise a signal at one thread           */
#define SYS_SIGACTION        46u /* install or read a disposition         */
#define SYS_SIGPROCMASK      47u /* change the blocked set                 */
#define SYS_SIGPENDING       48u /* read the pending set                   */
#define SYS_WAITPID          49u /* wait for a child, with options         */
#define SYS_EXECVE           50u /* replace the running image              */
#define SYS_CLONE            51u /* start a thread in this address space   */
#define SYS_CLOCK_GETTIME    52u /* read a clock by id                     */
#define SYS_GETTIMEOFDAY     53u /* read the wall clock                    */
#define SYS_LINK             54u /* create a hard link on NovusFS */
#define SYS_OPENAT           55u
#define SYS_PREAD            56u
#define SYS_PWRITE           57u
#define SYS_FSYNC            58u
#define SYS_WORKRUN          59u /* drain the kernel work queue             */

/* The port an application sends its service requests to. */
#define SVC_PORT_NAME "svc"

/* Request message type and the reply type the kernel uses for the status
 * word it writes into the caller's memory. */
#define SVC_REQ 0x0601u

/* The request an application sends. `out` points at an i64 in the
 * caller's memory; the kernel writes the operation's result there. */
typedef struct {
  UINT32 op;
  UINT32 flags;
  UINT64 a;
  UINT64 b;
  UINT64 c;
  UINT64 d;
  UINT64 out;
} svc_req_t;

/* Register the service port. Called once, before any program starts. */
void svc_init(void);

/* Run one service operation on behalf of the caller. `a`..`d` are the
 * operation's arguments and the return value is what the operation
 * produced. Implemented next to the operation table it dispatches into. */
INT64 svc_invoke(UINT32 op, UINT64 a, UINT64 b, UINT64 c, UINT64 d);

/* Non-zero when a task carrying `flags` may not run operation `op`. Shared
 * by the service handler and the trap dispatcher so the two paths enforce
 * exactly the same sandbox policy. */
int svc_sandbox_denies(UINT32 flags, UINT32 op);

/* The capability an operation needs, or 0 when every program may run it. */
UINT32 svc_cap_for_op(UINT32 op);

/* Operations that travel over the trap instead of the service port. */
int svc_is_transport(UINT32 op);

/* How many requests the service port served, and how many it refused. */
UINT32 svc_call_count(void);
UINT32 svc_refused_count(void);

/* The registry is indexed directly by operation number: row 0 is the
 * sentinel for "not an operation", and rows 1..SVC_OP_MAX are the closed
 * set of numbers the ABI knows about. `args == SVC_A_RESERVED` marks a
 * slot that is intentionally unassigned. */
typedef struct {
  UINT32      num;
  const char *name;
  UINT32      cap;
  UINT8       transport;
  UINT8       args;
  UINT32      max_len;
} svc_op_desc_t;

extern const svc_op_desc_t g_svc_ops[SVC_OP_MAX + 1u];

/* Lookups used by the service layer and the trap dispatcher. */
int svc_op_valid(UINT32 op);
const svc_op_desc_t *svc_op_desc(UINT32 op);

#endif /* NOVUS_SVC_H */
