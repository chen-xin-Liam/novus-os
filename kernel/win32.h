/**
 * Novus OS - Win32 compatibility layer, prototype (M9).
 *
 * The layer has two halves and no libc:
 *
 *   - kernel/pe.c maps a PE32+ image and fills its IAT with the thunks
 *     described here. Each thunk carries one API id in R10 and enters the
 *     single SYS_WIN32 system call.
 *   - kernel/win32.c answers that system call: console output, ticks,
 *     sleep and the simulated registry.
 *
 * Windows x64 passes the first argument in RCX, but `syscall` overwrites
 * RCX with the return address, so the thunk moves RCX to RDI before it
 * traps. RDI is callee-saved in that ABI, so the thunk parks it in the
 * caller's shadow space first and puts it back after the trap.
 */

#ifndef NOVUS_WIN32_H
#define NOVUS_WIN32_H

#include "uefi.h"
#include "idt.h"

/* README part 8: the numbered syscall table. 40 is the compatibility gate;
 * no other call is reachable from a TASK_ABI_WIN32 process. */
/* The compatibility gate; its number is 40, shared with the rest of the
 * operation table in svc.h. */
#include "svc.h"

/* Fixed addresses inside the compatibility process. They are clear of the
 * NUC image area (0x400000) and of each other:
 *
 *   0x50000000  PE image (relocated from its preferred base)
 *   0x42000000  TEB: two pages, installed as MSR_FS_BASE on every switch
 *   0x60000000  8 pages of API thunks (682 slots)
 *   0x60008000  user-mode dispatch stub page
 *   0x6000C000  CRT data symbols (msvcrt _commode/_fmode/__initenv)
 *   0x60010000  module TLS data (per-process, copied from the PE template)
 *   0x70000000  command line / image name
 *   0x90000000  return trampoline: ExitProcess(RAX)
 *   0xA0000000  user stack top (64 KiB below it)
 */
#define WIN32_IMAGE_BASE  0x0000000050000000ULL
#define WIN32_TEB_VA      0x0000000042000000ULL
#define WIN32_THUNK_VA    0x0000000060000000ULL
#define WIN32_THUNK_PAGES 8u
#define WIN32_TLS_DATA_VA 0x0000000060010000ULL
#define WIN32_ARGV_VA     0x0000000070000000ULL
#define WIN32_TRAMPOLINE  0x0000000090000000ULL
#define WIN32_STACK_TOP   0x00000000A0000000ULL
#define WIN32_STACK_MIN   0x0000000000010000ULL
#define WIN32_DATA_VA     0x000000006000C000ULL
#define WIN32_DATA_COMMODE_OFF 0x00u
#define WIN32_DATA_FMODE_OFF   0x04u
#define WIN32_DATA_INITENV_OFF 0x08u
#define WIN32_DATA_ARGC_OFF    0x10u
#define WIN32_DATA_ARGV_OFF    0x18u
#define WIN32_DATA_ERRNO_OFF   0x20u
#define WIN32_DATA_RAND_OFF    0x24u
#define WIN32_DATA_CLOCK_OFF   0x28u

/* Parked Sleep() waits here; nothing ever sends to it, so only the tick
 * deadline can wake the task. */
#define WIN32_SLEEP_PORT  0xFFFFFFFFFFFFFFFFULL

/* Thunk stride, see win32_thunk_bytes(). */
#define WIN32_THUNK_LEN 48u

/* ExitProcess .. GetTextMetricsA, indexed by id. Every id now has exactly one
 * row: GetLocalTime stopped aliasing GetSystemTime when the kernel grew a
 * time zone, so this counts ids and rows at once. */
#define WIN32_API_COUNT 300u

/* TEB field offsets, as the x64 ABI defines them: the self pointer at 0x30,
 * ClientId at 0x40 with both ids pointer-wide, StackBase/StackLimit at
 * 0x08/0x10, and the 64 inline TLS slots at 0x1480 - the offset a compiler
 * emitted for a thread-local variable reads through %fs. Slots 0 and 1 are
 * the image's TLS directory plus one reserved slot; TlsAlloc hands out the
 * rest. The slots live in a second page, so the TEB spans two. */
#define WIN32_TEB_SELF_OFF   0x030u
#define WIN32_TEB_PID_OFF    0x040u
#define WIN32_TEB_TID_OFF    0x048u
#define WIN32_TEB_TLS_OFF    0x1480u
#define WIN32_TEB_TLS_SLOTS  64u
/* One scratch slot the thunks use to hand the caller's RDI across the
 * syscall and take it back, so that RDI (callee-saved in the x64 ABI) comes
 * home untouched without any write above the stack pointer. It sits past the
 * TLS block, still inside the TEB's second page. */
#define WIN32_TEB_SCRATCH_OFF 0x1680u
#define WIN32_TEB_PAGES      2u

/* A page of hand-assembled x86-64 that certain imports are pointed at
 * instead of a thunk. DispatchMessageA is the first: it must call the
 * program's own window procedure, and a function pointer can only be
 * called from the program's own ring. The page holds a small stub that
 * reads the MSG, looks the procedure up in a table the kernel fills in
 * (one entry per window) and calls it. Layout of the page:
 *
 *   0x000  stub code
 *   0xF00  table: 16 function pointers, indexed by HWND & 0xF
 */
#define WIN32_GUI_STUB_VA  0x0000000060008000ULL
#define WIN32_GUI_TABLE_VA (WIN32_GUI_STUB_VA + 0xF00ULL)
#define WIN32_GUI_SLOTS    16u

/* The thunk ends in a two-byte `syscall`. A call that has to wait parks the
 * task and rewinds the frame by this much so the instruction replays. */
#define WIN32_SYSCALL_LEN  2u

void win32_init(void);

/* SYS_WIN32 entry. Called from trap.c with the frame the syscall came in
 * on; arguments are read from the Win64 registers and the user stack. */
void win32_syscall(trap_frame_t *f);

/* Drop the registry handles a process left open when it exits. */
void win32_owner_exit(UINT64 pid);

/* Map "<dll>!<func>" onto an API id, or -1 when the pair is not part of the
 * supported subset. DLL names are compared case-insensitively. */
int win32_api_lookup(const char *dll, const char *func);

/* Emit the machine code for one API id (exactly WIN32_THUNK_LEN bytes). */
void win32_thunk_bytes(UINT32 api_id, UINT8 out[WIN32_THUNK_LEN]);

/* Where the IAT entry for this API must point. Almost every id gets its
 * thunk slot; the few that have to run user code (DispatchMessageA) get
 * the stub page instead, because only the program's own ring may call the
 * program's own function pointers. */
UINT64 win32_api_entry(UINT32 api_id);

/* 1 when `name` (case-insensitive, path stripped) names a DLL whose exports
 * are provided by the built-in API table rather than a file on disk. API-set
 * names (api-ms-win-*, ext-ms-win-*) resolve through the same table. */
int win32_builtin_dll(const char *name);

/* Resolve a Windows-style path (backslashes, drive letter, mixed case) to an
 * existing canonical VFS path. Returns 0 and fills `resolved` plus the inode,
 * or -1 when no such entry exists. */
int win32_resolve_vfs_path(const char *path, char *resolved, UINT32 cap,
                           UINT32 *ino_out);

/* Fixed address of a CRT data import such as _commode, _fmode or __initenv,
 * or 0 for an ordinary function import. */
UINT64 win32_data_symbol(const char *dll, const char *name);

/* On-disk PE32+ DLL loader for the Win32 layer. See kernel/pe.c. */
struct task;
UINT64 pe_dll_load(struct task *t, const char *path, const char *logical_name);
UINT64 pe_dll_get_proc(struct task *t, UINT64 base, const char *name,
                       UINT32 ordinal, int by_ordinal);
int    pe_dll_release(struct task *t, UINT64 base);
UINT64 pe_dll_get_module(struct task *t, const char *name);
int    pe_dll_get_path(struct task *t, UINT64 base, char *out, UINT32 cap);
void   pe_dll_owner_exit(UINT64 pid);
int    pe_dll_is_module(UINT64 base);

#endif /* NOVUS_WIN32_H */
