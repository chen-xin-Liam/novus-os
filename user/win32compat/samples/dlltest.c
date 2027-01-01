/*
 * Novus OS - Win32 compatibility sample: load and call an on-disk DLL.
 *
 * Built -nostdlib with an explicit entry, like hello.c. The image embeds a
 * copy of sampledll.dll (generated into build/win32_dll_blob.h), writes it to
 * C:\sampledll.dll through CreateFileA/WriteFile, then loads that file with
 * LoadLibraryA("sampledll.dll") and calls its exports through GetProcAddress.
 * No companion file has to be seeded into the rootfs: the test is contained
 * in one image and prints one line per check.
 */

typedef unsigned int  DWORD;
typedef int           BOOL;
typedef void         *HANDLE;
typedef void         *HMODULE;
typedef void         *FARPROC;
typedef unsigned long long SIZE_T;

#define STD_OUTPUT_HANDLE ((DWORD)-11u)
#define GENERIC_WRITE     0x40000000u
#define CREATE_ALWAYS     2u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define INVALID_HANDLE_VALUE ((HANDLE)-1)

__declspec(dllimport) HANDLE __stdcall GetStdHandle(DWORD which);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE file, const void *buf,
                                                DWORD len, DWORD *written,
                                                void *overlapped);
__declspec(dllimport) HANDLE __stdcall CreateFileA(const char *name, DWORD access,
                                                   DWORD share, void *sec,
                                                   DWORD creation, DWORD flags,
                                                   HANDLE template);
__declspec(dllimport) BOOL __stdcall CloseHandle(HANDLE h);
__declspec(dllimport) HMODULE __stdcall LoadLibraryA(const char *name);
__declspec(dllimport) FARPROC __stdcall GetProcAddress(HMODULE mod, const char *name);
__declspec(dllimport) BOOL __stdcall FreeLibrary(HMODULE mod);
__declspec(dllimport) HMODULE __stdcall GetModuleHandleA(const char *name);
__declspec(dllimport) DWORD __stdcall GetModuleFileNameA(HMODULE mod, char *buf,
                                                          DWORD size);
__declspec(dllimport) DWORD __stdcall GetLastError(void);
__declspec(dllimport) void __stdcall ExitProcess(DWORD code);

#include "win32_dll_blob.h"

static HANDLE g_out;

static DWORD text_len(const char *s) {
  DWORD n = 0;

  while (s[n] != '\0') {
    n++;
  }
  return n;
}

static void out(const char *s) {
  DWORD written = 0;

  while (*s != '\0') {
    DWORD n = text_len(s);
    DWORD part = n > 64u ? 64u : n;

    WriteFile(g_out, s, part, &written, 0);
    s += part;
  }
}

static void append_num(char *dst, DWORD *n, unsigned long long v) {
  char digits[24];
  int  i = 0;

  if (v == 0ull) {
    digits[i++] = '0';
  }
  while (v != 0ull && i < 23) {
    digits[i++] = (char)('0' + (char)(v % 10ull));
    v /= 10ull;
  }
  while (i > 0 && *n + 1u < 64u) {
    dst[(*n)++] = digits[--i];
  }
  dst[*n] = '\0';
}

static void append_str(char *dst, DWORD *n, const char *src) {
  while (*src != '\0' && *n + 1u < 63u) {
    dst[(*n)++] = *src++;
  }
  dst[*n] = '\0';
}

static void line(const char *a, const char *b, unsigned long long v,
                 int with_num) {
  char  buf[64];
  DWORD n = 0;

  append_str(buf, &n, a);
  if (b != 0) {
    append_str(buf, &n, b);
  }
  if (with_num) {
    append_num(buf, &n, v);
  }
  append_str(buf, &n, "\n");
  out(buf);
}

static int write_dll_file(void) {
  HANDLE h;
  DWORD  off = 0;
  DWORD  total = k_sampledll_dll_len;

  h = CreateFileA("C:\\sampledll.dll", GENERIC_WRITE, 0u, 0,
                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
  if (h == 0 || h == INVALID_HANDLE_VALUE) {
    return 0;
  }
  while (off < total) {
    DWORD chunk = total - off;
    DWORD wrote = 0;

    if (chunk > 4096u) {
      chunk = 4096u;
    }
    if (!WriteFile(h, k_sampledll_dll + off, chunk, &wrote, 0) ||
        wrote != chunk) {
      CloseHandle(h);
      return 0;
    }
    off += wrote;
  }
  CloseHandle(h);
  return 1;
}

typedef int (__cdecl *fn_add_t)(int, int);
typedef int (__cdecl *fn_mul_t)(int, int);
typedef const char *(__cdecl *fn_name_t)(void);

void novus_win32_main(void) {
  HMODULE mod;
  fn_add_t add;
  fn_mul_t mul;
  fn_name_t name;
  char path[128];
  DWORD n;
  int ok = 1;

  g_out = GetStdHandle(STD_OUTPUT_HANDLE);
  out("dlltest: start\n");

  if (!write_dll_file()) {
    line("dlltest: write failed err=", 0, GetLastError(), 1);
    ExitProcess(1);
  }
  line("dlltest: wrote bytes=", 0, k_sampledll_dll_len, 1);
  line("dlltest: prehandle=", 0,
       (unsigned long long)GetModuleHandleA("sampledll.dll"), 1);

  mod = LoadLibraryA("sampledll.dll");
  if (mod == 0) {
    line("dlltest: load failed err=", 0, GetLastError(), 1);
    ExitProcess(2);
  }
  line("dlltest: load ok base=", 0, (unsigned long long)mod, 1);
  ok = ok && GetModuleHandleA("sampledll.dll") == mod;

  path[0] = '\0';
  n = GetModuleFileNameA(mod, path, (DWORD)sizeof(path));
  if (n > 0 && n < sizeof(path)) {
    path[n] = '\0';
    line("dlltest: path=", path, 0, 0);
  } else {
    line("dlltest: path error", 0, 0, 0);
    ok = 0;
  }

  add = (fn_add_t)GetProcAddress(mod, "dll_add");
  mul = (fn_mul_t)GetProcAddress(mod, "dll_mul");
  name = (fn_name_t)GetProcAddress(mod, "dll_name");
  if (add == 0 || mul == 0 || name == 0) {
    line("dlltest: proc failed err=", 0, GetLastError(), 1);
    ExitProcess(3);
  }
  line("dlltest: add=", 0, (unsigned long long)add(3, 4), 1);
  line("dlltest: mul=", 0, (unsigned long long)mul(6, 7), 1);
  out("dlltest: name=");
  out(name());
  out("\n");
  ok = ok && add(3, 4) == 7 && mul(6, 7) == 42 &&
       name() != 0 && name()[0] == 's';
  ok = ok && FreeLibrary(mod) != 0;

  line("dlltest: ", ok ? "PASS" : "FAIL", 0, 0);
  out("dlltest: done\n");
  ExitProcess(ok ? 0u : 4u);
}
