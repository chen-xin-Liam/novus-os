/**
 * Novus OS - M9 Win32 compatibility self-test and GUI panel.
 *
 * Exercises the API surface added for normal Windows applications:
 * registry v2 (Unicode keys/values, create/enumerate/delete/query info),
 * the Unicode file-system surface (FindFirstFileW/FindNextFileW, Chinese
 * filenames, copy/move/delete, attributes, temp files, full paths),
 * synchronization objects, Unicode environment/system calls and the
 * shlwapi/shell path helpers. Results are printed to the console and drawn
 * in a native window so a QEMU screenshot records the live run.
 *
 * This is a compatibility self-test, not WeChat/QQ/DingTalk: those are
 * Electron/Qt packages that additionally need multi-threading, SEH, COM and
 * a Chromium-class GUI stack, which this layer does not claim to run.
 */

typedef unsigned long long u64;
typedef unsigned int       u32;
typedef long long          i64;
typedef int                i32;
typedef char               i8;
typedef short              i16;
typedef unsigned short     u16;
typedef unsigned char      u8;

typedef struct { i32 left, top, right, bottom; } RECT;

typedef struct {
  u64 hwnd;
  u32 message;
  u32 pad;
  u64 wparam;
  i64 lparam;
  u32 time;
  i32 x, y;
} MSG;

typedef struct {
  u32 cbSize;
  u32 style;
  u64 lpfnWndProc;
  i32 cbClsExtra;
  i32 cbWndExtra;
  u64 hInstance;
  u64 hIcon;
  u64 hCursor;
  u64 hbrBackground;
  u64 lpszMenuName;
  u64 lpszClassName;
  u64 hIconSm;
} WNDCLASSEX;

typedef struct {
  u64 hdc;
  u32 fErase;
  RECT rcPaint;
  u32 fRestore;
  u32 fIncUpdate;
  i8  reserved[32];
} PAINTSTRUCT;

typedef struct {
  u32 dwFileAttributes;
  u32 ftCreation[2];
  u32 ftAccess[2];
  u32 ftWrite[2];
  u32 nFileSizeHigh;
  u32 nFileSizeLow;
  u32 dwReserved0;
  u32 dwReserved1;
  u16 cFileName[260];
  u16 cAlternateFileName[14];
} WIN32_FIND_DATAW;

typedef struct {
  u32 dwFileAttributes;
  u32 ftCreation[2];
  u32 ftAccess[2];
  u32 ftWrite[2];
  u32 nFileSizeHigh;
  u32 nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;

typedef struct {
  u32 dwOSVersionInfoSize;
  u32 dwMajorVersion;
  u32 dwMinorVersion;
  u32 dwBuildNumber;
  u32 dwPlatformId;
  u16 szCSDVersion[128];
} OSVERSIONINFOW;

typedef struct {
  u16 wProcessorArchitecture;
  u16 wReserved;
  u32 dwPageSize;
  u64 lpMinimumApplicationAddress;
  u64 lpMaximumApplicationAddress;
  u64 dwActiveProcessorMask;
  u32 dwNumberOfProcessors;
  u32 dwProcessorType;
  u32 dwAllocationGranularity;
  u16 wProcessorLevel;
  u16 wProcessorRevision;
} SYSTEM_INFO;

typedef struct {
  u32 cb;
  u64 lpReserved;
  u64 lpDesktop;
  u64 lpTitle;
  u32 dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
  u32 dwFillAttribute, dwFlags;
  u16 wShowWindow, cbReserved2;
  u64 lpReserved2;
  u64 hStdInput, hStdOutput, hStdError;
} STARTUPINFOW;

typedef struct {
  u32 low;
  u32 high;
} EVENT_REGION;

#define INVALID_HANDLE_VALUE ((u64)-1)
#define HKEY_CURRENT_USER 0x80000001ULL
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define REG_SZ 1u
#define REG_EXPAND_SZ 2u
#define REG_DWORD 4u
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define STD_OUTPUT_HANDLE ((u32)-11)

__declspec(dllimport) void *GetStdHandle(u32 which);
__declspec(dllimport) int   WriteConsoleA(void *h, const void *text,
                                          u32 len, u32 *written, void *ov);
__declspec(dllimport) void  ExitProcess(u32 code);
__declspec(dllimport) u64   RegisterClassExA(const WNDCLASSEX *wc);
__declspec(dllimport) u64   CreateWindowExA(u32 ex, const char *cls,
                                            const char *title, u32 style,
                                            i32 x, i32 y, i32 w, i32 h,
                                            u64 parent, u64 menu, u64 inst,
                                            void *param);
__declspec(dllimport) int   GetMessageA(u64 hwnd, MSG *msg, u32 lo, u32 hi);
__declspec(dllimport) int   TranslateMessage(const MSG *msg);
__declspec(dllimport) i64   DispatchMessageA(const MSG *msg);
__declspec(dllimport) i64   DefWindowProcA(u64 hwnd, u32 msg, u64 wp, i64 lp);
__declspec(dllimport) int   ShowWindow(u64 hwnd, i32 cmd);
__declspec(dllimport) u64   BeginPaint(u64 hwnd, PAINTSTRUCT *ps);
__declspec(dllimport) int   EndPaint(u64 hwnd, const PAINTSTRUCT *ps);
__declspec(dllimport) u64   CreateSolidBrush(u32 colorref);
__declspec(dllimport) int   FillRect(u64 hdc, const RECT *r, u64 brush);
__declspec(dllimport) u64   SetTextColor(u64 hdc, u32 colorref);
__declspec(dllimport) i32   SetBkMode(u64 hdc, i32 mode);
__declspec(dllimport) int   TextOutA(u64 hdc, i32 x, i32 y, const char *s,
                                     i32 count);

/* kernel32 / advapi32 Unicode & management calls under test. */
__declspec(dllimport) u32   GetLastError(void);
__declspec(dllimport) u32   RegCreateKeyExW(u64 key, const u16 *sub,
                                            u32 reserved, u16 *cls, u32 opts,
                                            u32 sam, void *sec, u64 *out,
                                            u32 *disp);
__declspec(dllimport) u32   RegOpenKeyExW(u64 key, const u16 *sub, u32 opts,
                                          u32 sam, u64 *out);
__declspec(dllimport) u32   RegSetValueExW(u64 key, const u16 *name,
                                           u32 reserved, u32 type,
                                           const void *data, u32 bytes);
__declspec(dllimport) u32   RegQueryValueExW(u64 key, const u16 *name,
                                             u32 *reserved, u32 *type,
                                             void *data, u32 *bytes);
__declspec(dllimport) u32   RegEnumKeyExW(u64 key, u32 index, u16 *name,
                                          u32 *name_len, u32 *reserved,
                                          u16 *cls, u32 *cls_len, void *ft);
__declspec(dllimport) u32   RegEnumValueW(u64 key, u32 index, u16 *name,
                                          u32 *name_len, u32 *reserved,
                                          u32 *type, u8 *data, u32 *bytes);
__declspec(dllimport) u32   RegQueryInfoKeyW(u64 key, u16 *cls, u32 *cls_len,
                                             u32 *reserved, u32 *subkeys,
                                             u32 *max_sub, u32 *max_cls,
                                             u32 *values, u32 *max_valname,
                                             u32 *max_valdata, u32 *sec,
                                             void *ft);
__declspec(dllimport) u32   RegDeleteKeyW(u64 key, const u16 *sub);
__declspec(dllimport) u32   RegCloseKey(u64 key);

__declspec(dllimport) u64   FindFirstFileW(const u16 *pat,
                                           WIN32_FIND_DATAW *fd);
__declspec(dllimport) int   FindNextFileW(u64 h, WIN32_FIND_DATAW *fd);
__declspec(dllimport) int   FindClose(u64 h);
__declspec(dllimport) u64   CreateFileW(const u16 *path, u32 access, u32 share,
                                        void *sec, u32 disp, u32 flags,
                                        u64 templ);
__declspec(dllimport) int   WriteFile(u64 h, const void *buf, u32 len,
                                      u32 *written, void *ov);
__declspec(dllimport) int   CloseHandle(u64 h);
__declspec(dllimport) int   CreateDirectoryW(const u16 *path, void *sec);
__declspec(dllimport) int   RemoveDirectoryW(const u16 *path);
__declspec(dllimport) int   DeleteFileW(const u16 *path);
__declspec(dllimport) int   CopyFileW(const u16 *src, const u16 *dst,
                                      int fail_if_exists);
__declspec(dllimport) int   MoveFileW(const u16 *src, const u16 *dst);
__declspec(dllimport) int   GetFileAttributesExW(const u16 *path, u32 level,
                                                 WIN32_FILE_ATTRIBUTE_DATA *d);
__declspec(dllimport) u32   GetCurrentDirectoryW(u32 cap, u16 *buf);
__declspec(dllimport) u32   GetFullPathNameW(const u16 *path, u32 cap,
                                             u16 *buf, u16 **part);
__declspec(dllimport) u32   GetTempFileNameW(const u16 *dir, const u16 *pre,
                                             u32 unique, u16 *out);
__declspec(dllimport) int   GetDiskFreeSpaceExW(const u16 *dir, u64 *avail,
                                                u64 *total, u64 *total_free);

__declspec(dllimport) u64   CreateEventW(void *sec, int manual, int initial,
                                         const u16 *name);
__declspec(dllimport) int   SetEvent(u64 h);
__declspec(dllimport) int   ResetEvent(u64 h);
__declspec(dllimport) u32   WaitForSingleObject(u64 h, u32 ms);
__declspec(dllimport) u32   WaitForMultipleObjects(u32 count, const u64 *h,
                                                   int all, u32 ms);
__declspec(dllimport) u64   CreateMutexW(void *sec, int owner, const u16 *name);
__declspec(dllimport) int   ReleaseMutex(u64 h);
__declspec(dllimport) u64   CreateSemaphoreW(void *sec, i32 initial, i32 max,
                                             const u16 *name);
__declspec(dllimport) int   ReleaseSemaphore(u64 h, i32 count, i32 *prev);

__declspec(dllimport) int   GetVersionExW(OSVERSIONINFOW *vi);
__declspec(dllimport) u16  *GetEnvironmentStringsW(void);
__declspec(dllimport) int   FreeEnvironmentStringsW(u16 *block);
__declspec(dllimport) u32   ExpandEnvironmentStringsW(const u16 *src, u16 *dst,
                                                      u32 cap);
__declspec(dllimport) int   GetUserNameW(u16 *buf, u32 *size);
__declspec(dllimport) int   GetComputerNameW(u16 *buf, u32 *size);
__declspec(dllimport) int   GetStartupInfoW(STARTUPINFOW *si);
__declspec(dllimport) void  GetNativeSystemInfo(SYSTEM_INFO *si);
__declspec(dllimport) const u16 *GetCommandLineW(void);
__declspec(dllimport) u16 **CommandLineToArgvW(const u16 *cmd, i32 *argc);
__declspec(dllimport) int   lstrcmpiW(const u16 *a, const u16 *b);
__declspec(dllimport) int   lstrcmpW(const u16 *a, const u16 *b);

__declspec(dllimport) u16  *PathCombineW(u16 *dst, const u16 *dir,
                                         const u16 *file);
__declspec(dllimport) u16  *PathFindFileNameW(const u16 *path);
__declspec(dllimport) int   PathRemoveFileSpecW(u16 *path);
__declspec(dllimport) int   PathFileExistsW(const u16 *path);
__declspec(dllimport) int   PathIsDirectoryW(const u16 *path);

/* ---- tiny no-CRT helpers ------------------------------------------------ */

static u32 str_len(const char *s) {
  u32 n = 0;
  while (s[n] != 0) n++;
  return n;
}

static void mem_zero(void *p, u32 n) {
  u8 *b = (u8 *)p;
  u32 i;
  for (i = 0; i < n; i++) b[i] = 0;
}

static u32 wlen(const u16 *s) {
  u32 n = 0;
  while (s[n] != 0) n++;
  return n;
}

static int weq(const u16 *a, const u16 *b) {
  u32 i = 0;
  while (a[i] != 0 || b[i] != 0) {
    if (a[i] != b[i]) return 0;
    i++;
  }
  return 1;
}

static int wcontains(const u16 *hay, const u16 *needle) {
  u32 i, j;
  for (i = 0; hay[i] != 0; i++) {
    j = 0;
    while (needle[j] != 0 && hay[i + j] == needle[j]) j++;
    if (needle[j] == 0) return 1;
  }
  return 0;
}

static void console_raw(const char *s) {
  u32 written = 0;
  WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), s, str_len(s), &written, 0);
}

static void say_num(u32 v) {
  char buf[16];
  u32 n = 0, i;
  char tmp[12];
  if (v == 0) {
    console_raw("0");
    return;
  }
  while (v != 0 && n < 12) {
    tmp[n++] = (char)('0' + (v % 10));
    v /= 10;
  }
  for (i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
  buf[n] = 0;
  console_raw(buf);
}

static char g_err_buf[160];
static const char *why_err(const char *tag) {
  u32 e = GetLastError();
  u32 p = 0;
  char tmp[12];
  u32 n = 0;
  while (tag[p] != 0 && p < 96) { g_err_buf[p] = tag[p]; p++; }
  g_err_buf[p++] = ' ';
  g_err_buf[p++] = 'e';
  g_err_buf[p++] = 'r';
  g_err_buf[p++] = 'r';
  g_err_buf[p++] = '=';
  if (e == 0) tmp[n++] = '0';
  while (e != 0 && n < 11) { tmp[n++] = (char)('0' + (e % 10)); e /= 10; }
  while (n > 0 && p < 157) g_err_buf[p++] = tmp[--n];
  g_err_buf[p] = 0;
  return g_err_buf;
}

#define MAX_TESTS 32
static char g_title[MAX_TESTS][96];
static char g_detail[MAX_TESTS][160];
static u8   g_pass[MAX_TESTS];
static u32  g_count;
static u32  g_fail;

static void record(const char *title, int ok, const char *detail) {
  u32 i = g_count;
  if (i >= MAX_TESTS) return;
  for (i = 0; title[i] != 0 && i < 95; i++) g_title[g_count][i] = title[i];
  g_title[g_count][i] = 0;
  for (i = 0; detail[i] != 0 && i < 159; i++) g_detail[g_count][i] = detail[i];
  g_detail[g_count][i] = 0;
  g_pass[g_count] = (u8)(ok ? 1 : 0);
  if (!ok) g_fail++;
  g_count++;
  console_raw("[COMPAT] ");
  console_raw(ok ? "PASS  " : "FAIL  ");
  console_raw(title);
  console_raw(" : ");
  console_raw(detail);
  console_raw("\n");
}

/* ---- tests -------------------------------------------------------------- */

static void test_registry(void) {
  u64 hk = 0, child = 0;
  u32 disp = 0, type = 0, cb = 0, nlen = 0, subkeys = 0, values = 0;
  u16 val[64];
  u16 name[64];
  u32 dw = 0x20270101u;
  u32 ok = 1;
  const char *why = "ok";
  const u16 *want = (const u16 *)L"%SYSTEMROOT%\\Novus App";

  if (RegCreateKeyExW(HKEY_CURRENT_USER, (const u16 *)L"Software\\NovusCompat\\Native",
                      0, 0, 0, 0xF003Fu, 0, &hk, &disp) != 0) { ok = 0; why = "create@1"; }
  if (ok && RegSetValueExW(hk, (const u16 *)L"InstallDir", 0, REG_EXPAND_SZ,
                           want, (u32)((wlen(want) + 1) * 2)) != 0) { ok = 0; why = "set@2"; }
  if (ok && RegSetValueExW(hk, (const u16 *)L"Version", 0, REG_DWORD,
                           &dw, 4) != 0) { ok = 0; why = "set@3"; }
  cb = (u32)sizeof(val);
  if (ok && RegQueryValueExW(hk, (const u16 *)L"InstallDir", 0, &type,
                             val, &cb) != 0) { ok = 0; why = "query@4"; }
  if (ok && (type != REG_EXPAND_SZ || !weq(val, want) ||
             cb != (wlen(want) + 1) * 2)) { ok = 0; why = "verify@5"; }
  record("Registry v2 create / set / query W", ok,
         ok ? "InstallDir=REG_EXPAND_SZ, Version=REG_DWORD" : why);

  ok = 1;
  why = "ok";
  nlen = 64;
  type = 0;
  cb = 0;
  if (RegEnumValueW(hk, 0, name, &nlen, 0, &type, 0, &cb) != 0) { ok = 0; why = "enum@1"; }
  if (ok && nlen == 0) { ok = 0; why = "enumlen@2"; }
  if (ok && RegCreateKeyExW(hk, (const u16 *)L"Child", 0, 0, 0, 0xF003Fu, 0,
                            &child, &disp) != 0) { ok = 0; why = "child@3"; }
  if (ok) RegCloseKey(child);
  subkeys = values = 0;
  if (ok && RegQueryInfoKeyW(hk, 0, 0, 0, &subkeys, 0, 0, &values, 0, 0,
                             0, 0) != 0) { ok = 0; why = "info@4"; }
  if (ok && (subkeys != 1 || values != 2)) { ok = 0; why = "counts@5"; }
  if (ok && RegDeleteKeyW(hk, (const u16 *)L"Child") != 0) { ok = 0; why = "delchild@6"; }
  if (ok && RegDeleteKeyW(HKEY_CURRENT_USER, (const u16 *)L"Software\\NovusCompat") != 0) { ok = 0; why = "deltree@7"; }
  if (hk != 0) RegCloseKey(hk);
  record("Registry v2 enum / info / delete", ok,
         ok ? "1 subkey, 2 values enumerated and removed" : why);
}

static void test_wide_files(void) {
  const u16 *dir = (const u16 *)L"C:\\NovusCompatDemo";
  const u16 *src = (const u16 *)L"C:\\NovusCompatDemo\\中文测试.txt";
  const u16 *cp  = (const u16 *)L"C:\\NovusCompatDemo\\副本.txt";
  const u16 *mv  = (const u16 *)L"C:\\NovusCompatDemo\\完成.txt";
  const char *text = "Novus Unicode file test\n";
  WIN32_FIND_DATAW fd;
  WIN32_FILE_ATTRIBUTE_DATA ad;
  u64 h, fh;
  u32 written = 0;
  u32 ok = 1;
  const char *why = "ok";
  int found = 0;

  DeleteFileW(src);
  DeleteFileW(cp);
  DeleteFileW(mv);
  RemoveDirectoryW(dir);
  if (!CreateDirectoryW(dir, 0)) {
    /* Already existing is fine for repeated runs. */
  }
  fh = CreateFileW(src, GENERIC_WRITE, 0, 0, CREATE_ALWAYS,
                   FILE_ATTRIBUTE_NORMAL, 0);
  if (fh == INVALID_HANDLE_VALUE) ok = 0;
  if (ok && (!WriteFile(fh, text, str_len(text), &written, 0) ||
             written != str_len(text))) ok = 0;
  if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);

  fh = FindFirstFileW((const u16 *)L"C:\\NovusCompatDemo\\*.txt", &fd);
  if (fh == INVALID_HANDLE_VALUE) {
    ok = 0;
  } else {
    if (weq(fd.cFileName, (const u16 *)L"中文测试.txt")) found = 1;
    while (FindNextFileW(fh, &fd)) {
      if (weq(fd.cFileName, (const u16 *)L"中文测试.txt")) found = 1;
    }
    FindClose(fh);
  }
  if (!found) ok = 0;
  record("Unicode file write + FindFirstFileW", ok,
         ok ? "found 中文测试.txt via WIN32_FIND_DATAW" : "missing");

  ok = 1;
  why = "ok";
  mem_zero(&ad, (u32)sizeof(ad));
  if (!GetFileAttributesExW(src, 0, &ad)) { ok = 0; why = "attr@1"; }
  if (ok && (ad.dwFileAttributes & 0x10u) != 0) { ok = 0; why = "attr@2"; }
  if (ok && ad.nFileSizeLow != str_len(text)) { ok = 0; why = "size@3"; }
  if (ok && !PathFileExistsW((const u16 *)L"C:\\NovusCompatDemo")) { ok = 0; why = "exists@4"; }
  if (ok && !PathIsDirectoryW((const u16 *)L"C:\\NovusCompatDemo")) { ok = 0; why = "isdir@5"; }
  if (ok && !CopyFileW(src, cp, 0)) { ok = 0; why = "copy@6"; }
  if (ok && !MoveFileW(cp, mv)) { ok = 0; why = "move@7"; }
  if (ok && !PathFileExistsW(mv)) { ok = 0; why = "mv@8"; }
  if (ok && !DeleteFileW(mv)) { ok = 0; why = "delmv@9"; }
  if (ok && !DeleteFileW(src)) { ok = 0; why = "delsrc@10"; }
  if (ok && !RemoveDirectoryW(dir)) { ok = 0; why = "rmdir@11"; }
  record("Unicode copy / move / attrs / delete", ok,
         ok ? "copied -> 副本.txt -> 完成.txt and cleaned up" : why_err(why));
}

static void test_paths_and_temp(void) {
  u16 cwd[260], full[260], temp[260], comb[260], buf[260];
  u16 *part = 0;
  u64 avail = 0, total = 0, free_total = 0;
  u32 ok = 1;
  u32 i, n;

  if (GetCurrentDirectoryW(260, cwd) == 0) ok = 0;
  if (ok && !weq(PathCombineW(comb, (const u16 *)L"C:\\Novus",
                              (const u16 *)L"demo.txt"),
                     (const u16 *)L"C:\\Novus\\demo.txt")) ok = 0;
  if (ok && !weq(PathFindFileNameW(comb), (const u16 *)L"demo.txt")) ok = 0;
  if (ok) {
    for (i = 0; comb[i] != 0 && i < 259; i++) buf[i] = comb[i];
    buf[i] = 0;
    if (!PathRemoveFileSpecW(buf) || !weq(buf, (const u16 *)L"C:\\Novus")) ok = 0;
  }
  n = GetFullPathNameW((const u16 *)L"NovusCompatDemo\\中文测试.txt", 260,
                       full, &part);
  if (n == 0 || !wcontains(full, (const u16 *)L"NovusCompatDemo")) ok = 0;
  if (ok && part != 0 && !weq(part, (const u16 *)L"中文测试.txt")) ok = 0;
  n = GetTempFileNameW((const u16 *)L"C:\\", (const u16 *)L"nv", 0, temp);
  if (n == 0 || !PathFileExistsW(temp)) ok = 0;
  if (ok) DeleteFileW(temp);
  if (!GetDiskFreeSpaceExW((const u16 *)L"C:\\", &avail, &total, &free_total) ||
      total == 0) ok = 0;
  record("Path / full path / temp file W", ok,
         ok ? "combined C:\\Novus\\demo.txt and temp file created" : "error");
}

static void test_sync(void) {
  u64 ev, ev2, mx, sem, arr[2];
  i32 prev = -1;
  u32 ok = 1;
  const char *why = "ok";

  ev = CreateEventW(0, 1, 1, 0);       /* manual reset, initially signaled */
  if (ev == 0) { ok = 0; why = "ev@1"; }
  if (ok && WaitForSingleObject(ev, 0) != WAIT_OBJECT_0) { ok = 0; why = "ev@2"; }
  if (ok && !ResetEvent(ev)) { ok = 0; why = "ev@3"; }
  if (ok && WaitForSingleObject(ev, 0) != WAIT_TIMEOUT) { ok = 0; why = "ev@4"; }
  if (ok && !SetEvent(ev)) { ok = 0; why = "ev@5"; }
  ev2 = CreateEventW(0, 1, 1, 0);
  if (ok && ev2 == 0) { ok = 0; why = "ev2@6"; }
  arr[0] = ev;
  arr[1] = ev2;
  if (ok && WaitForMultipleObjects(2, arr, 1, 0) != WAIT_OBJECT_0) { ok = 0; why = "multi@7"; }

  mx = CreateMutexW(0, 1, 0);          /* initially owned by caller */
  if (ok && mx == 0) { ok = 0; why = "mx@8"; }
  if (ok && WaitForSingleObject(mx, 0) != WAIT_TIMEOUT) { ok = 0; why = "mx@9"; }
  if (ok && !ReleaseMutex(mx)) { ok = 0; why = "mx@10"; }
  if (ok && WaitForSingleObject(mx, 0) != WAIT_OBJECT_0) { ok = 0; why = "mx@11"; }

  sem = CreateSemaphoreW(0, 0, 2, 0);
  if (ok && sem == 0) { ok = 0; why = "sem@12"; }
  if (ok && WaitForSingleObject(sem, 0) != WAIT_TIMEOUT) { ok = 0; why = "sem@13"; }
  if (ok && !ReleaseSemaphore(sem, 2, &prev)) { ok = 0; why = "sem@14"; }
  if (ok && prev != 0) { ok = 0; why = "sem@15"; }
  if (ok && WaitForSingleObject(sem, 0) != WAIT_OBJECT_0) { ok = 0; why = "sem@16"; }
  if (ok && WaitForSingleObject(sem, 0) != WAIT_OBJECT_0) { ok = 0; why = "sem@17"; }
  if (ok && WaitForSingleObject(sem, 0) != WAIT_TIMEOUT) { ok = 0; why = "sem@18"; }
  record("Events / mutex / semaphore / wait", ok,
         ok ? "signaled, reset, owner, counts and timeout verified" : why);
}

static void test_env_and_system(void) {
  u16 out[260], user[64], comp[64];
  u16 *envp;
  u32 size = 64, ok = 1;
  u32 i;
  OSVERSIONINFOW vi;
  STARTUPINFOW si;
  SYSTEM_INFO sysi;
  const char *why = "ok";
  const u16 *want = (const u16 *)L"C:\\Windows\\System32";

  if (ExpandEnvironmentStringsW((const u16 *)L"%SYSTEMROOT%\\System32", out, 260) == 0 ||
      !weq(out, want)) { ok = 0; why = "expand@1"; }
  envp = GetEnvironmentStringsW();
  if (envp == 0) {
    ok = 0; why = "env@2";
  } else {
    int found = 0;
    u16 *p = envp;
    for (i = 0; i < 2000 && *p != 0; i++) {
      if (wcontains(p, (const u16 *)L"USERNAME=alice")) found = 1;
      while (*p != 0) p++;
      p++;
    }
    if (!found) { ok = 0; why = "env@3"; }
    FreeEnvironmentStringsW(envp);
  }
  mem_zero(&vi, (u32)sizeof(vi));
  vi.dwOSVersionInfoSize = (u32)sizeof(vi);
  if (!GetVersionExW(&vi) || vi.dwMajorVersion < 6) { ok = 0; why = "ver@4"; }
  if (!GetUserNameW(user, &size) || !weq(user, (const u16 *)L"alice")) { ok = 0; why = "user@5"; }
  size = 64;
  if (!GetComputerNameW(comp, &size) || !weq(comp, (const u16 *)L"NOVUS")) { ok = 0; why = "comp@6"; }
  mem_zero(&si, (u32)sizeof(si));
  GetStartupInfoW(&si);
  if (si.cb != 104) { ok = 0; why = "startup@7"; }
  mem_zero(&sysi, (u32)sizeof(sysi));
  GetNativeSystemInfo(&sysi);
  if (sysi.wProcessorArchitecture != 9) { ok = 0; why = "arch@8"; }
  record("Environment / system info W", ok,
         ok ? "expanded %SYSTEMROOT%, env block, version, user, CPU arch" : why);
}

static void test_shell_strings(void) {
  i32 argc = 0;
  u16 **argv;
  u16 empty[1];
  u16 comb[260];
  u32 ok = 1;
  const char *why = "ok";

  empty[0] = 0;
  if (lstrcmpiW((const u16 *)L"Novus", (const u16 *)L"NOVUS") != 0) { ok = 0; why = "cmpi@1"; }
  if (lstrcmpW((const u16 *)L"abc", (const u16 *)L"abd") >= 0) { ok = 0; why = "cmp@2"; }
  if (!weq(PathCombineW(comb, empty, (const u16 *)L"C:\\Program Files\\Novus"),
           (const u16 *)L"C:\\Program Files\\Novus")) { ok = 0; why = "combine@3"; }
  argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv == 0) { ok = 0; why = "argvnull@4"; }
  if (ok && argc < 1) { ok = 0; why = "argc0@4"; }
  if (ok && !wcontains(argv[0], (const u16 *)L"compatdemo")) { ok = 0; why = "argv0@5"; }
  record("CommandLineToArgvW / lstrcmpiW", ok,
         ok ? "parsed argv[0] = compatdemo.exe, case-fold compare" : why_err(why));
}

/* ---- window ------------------------------------------------------------- */

static u64 g_hwnd;

static i64 WndProc(u64 hwnd, u32 msg, u64 wp, i64 lp) {
  (void)lp;
  switch (msg) {
  case 0x000Fu: { /* WM_PAINT */
    PAINTSTRUCT ps;
    u64 hdc;
    RECT r;
    u32 i;

    mem_zero(&ps, (u32)sizeof(ps));
    hdc = BeginPaint(hwnd, &ps);
    if (hdc == 0) return 0;
    r.left = 0; r.top = 0; r.right = 680; r.bottom = 500;
    FillRect(hdc, &r, CreateSolidBrush(0x00FFFFFFu));
    r.left = 0; r.top = 0; r.right = 8; r.bottom = 500;
    FillRect(hdc, &r, CreateSolidBrush(0x00D07020u));

    SetBkMode(hdc, 1);
    SetTextColor(hdc, 0x00202020u);
    TextOutA(hdc, 28, 18, "Novus OS · Win32 兼容性验证面板",
             (i32)str_len("Novus OS · Win32 兼容性验证面板"));
    SetTextColor(hdc, 0x00707070u);
    TextOutA(hdc, 28, 44,
             "新增 81 个 Win32 API（381 导出）：Unicode / 注册表 v2 / 同步 / 路径 / 环境",
             (i32)str_len("新增 81 个 Win32 API（381 导出）：Unicode / 注册表 v2 / 同步 / 路径 / 环境"));

    for (i = 0; i < g_count; i++) {
      i32 y = 76 + (i32)i * 44;
      SetTextColor(hdc, g_pass[i] ? 0x00108030u : 0x002020C0u);
      TextOutA(hdc, 28, y, g_pass[i] ? "[PASS]" : "[FAIL]", 6);
      SetTextColor(hdc, 0x00202020u);
      TextOutA(hdc, 92, y, g_title[i], (i32)str_len(g_title[i]));
      SetTextColor(hdc, 0x00606060u);
      TextOutA(hdc, 92, y + 16, g_detail[i], (i32)str_len(g_detail[i]));
    }
    SetTextColor(hdc, 0x00808080u);
    TextOutA(hdc, 28, 452,
             "原生 Win32 自测程序（非微信 / QQ / 钉钉）；Electron / 多线程 / SEH / COM 尚待后续里程碑。",
             (i32)str_len("原生 Win32 自测程序（非微信 / QQ / 钉钉）；Electron / 多线程 / SEH / COM 尚待后续里程碑。"));
    EndPaint(hwnd, &ps);
    return 0;
  }
  case 0x0010u: /* WM_CLOSE */
  case 0x0002u: /* WM_DESTROY */
    DefWindowProcA(hwnd, msg, wp, lp);
    return 0;
  default:
    return DefWindowProcA(hwnd, msg, wp, lp);
  }
}

void novus_win32_main(void) {
  WNDCLASSEX wc;
  MSG msg;

  test_registry();
  test_wide_files();
  test_paths_and_temp();
  test_sync();
  test_env_and_system();
  test_shell_strings();

  console_raw("[COMPAT] ");
  console_raw(g_fail == 0 ? "ALL PASS " : "FAILURES ");
  say_num(g_count - g_fail);
  console_raw("/");
  say_num(g_count);
  console_raw("\n");

  mem_zero(&wc, (u32)sizeof(wc));
  wc.cbSize = (u32)sizeof(wc);
  wc.lpfnWndProc = (u64)&WndProc;
  wc.hbrBackground = 0xFFFFFFFFu;
  wc.lpszClassName = (u64)"NovusCompatDemo";
  RegisterClassExA(&wc);

  g_hwnd = CreateWindowExA(0, "NovusCompatDemo",
                           "Novus Win32 Compatibility Suite",
                           0, 150, 120, 680, 500, 0, 0, 0, 0);
  if (g_hwnd == 0) {
    console_raw("[COMPAT] CreateWindowExA failed\n");
    ExitProcess(2);
  }
  ShowWindow(g_hwnd, 1);

  while (GetMessageA(0, &msg, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessageA(&msg);
  }
  ExitProcess(g_fail == 0 ? 0u : 1u);
}
