/**
 * Novus OS - WPS Office compatibility self-test (Win32 layer, Unicode path).
 *
 * Exercises the WPS-specific API block added in the twenty-eighth Win32
 * expansion: Unicode window classes/windows/messages/GDI, locale and code
 * page queries (zh-CN + en-US), shell known folders, OLE initialization and
 * activation fallback, IMM32 input-method context, visual themes, DWM
 * composition, winmm timing and the Kingsoft registry layout.
 *
 * This is a native Win32 compatibility self-test. Real WPS Office is a
 * large Qt/CEF desktop suite; this sample verifies the API surface its
 * startup path imports on this layer rather than claiming to be WPS.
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
} WNDCLASSEXW;

typedef struct {
  u64 hdc;
  u32 fErase;
  RECT rcPaint;
  u32 fRestore;
  u32 fIncUpdate;
  i8  reserved[32];
} PAINTSTRUCT;

typedef struct {
  i32 lfHeight;
  i32 lfWidth;
  i32 lfEscapement;
  i32 lfOrientation;
  i32 lfWeight;
  u8  lfItalic;
  u8  lfUnderline;
  u8  lfStrikeOut;
  u8  lfCharSet;
  u8  lfOutPrecision;
  u8  lfClipPrecision;
  u8  lfQuality;
  u8  lfPitchAndFamily;
  u16 lfFaceName[32];
} LOGFONTW;

#define HKEY_CURRENT_USER 0x80000001ULL
#define KEY_ALL_ACCESS 0xF003Fu
#define REG_SZ 1u
#define STD_OUTPUT_HANDLE ((u32)-11)
#define LOCALE_RETURN_NUMBER 0x20000000u
#define S_OK 0x00000000u
#define REGDB_E_CLASSNOTREG 0x80040154u

/* kernel32 / advapi32 */
__declspec(dllimport) void *GetStdHandle(u32 which);
__declspec(dllimport) int   WriteConsoleA(void *h, const void *text,
                                          u32 len, u32 *written, void *ov);
__declspec(dllimport) void  ExitProcess(u32 code);
__declspec(dllimport) u32   GetUserDefaultUILanguage(void);
__declspec(dllimport) u32   GetSystemDefaultUILanguage(void);
__declspec(dllimport) u32   GetSystemDefaultLangID(void);
__declspec(dllimport) u32   GetLocaleInfoW(u32 lcid, u32 type, u16 *buf,
                                           i32 cch);
__declspec(dllimport) u32   GetLocaleInfoA(u32 lcid, u32 type, char *buf,
                                           i32 cch);
__declspec(dllimport) int   GetStringTypeW(u32 info, const u16 *src, i32 cch,
                                           u16 *out);
__declspec(dllimport) int   IsValidLocale(u32 lcid, u32 flags);
__declspec(dllimport) u32   RegCreateKeyExW(u64 key, const u16 *sub,
                                            u32 reserved, u16 *cls, u32 opts,
                                            u32 sam, void *sec, u64 *out,
                                            u32 *disp);
__declspec(dllimport) u32   RegSetValueExW(u64 key, const u16 *name,
                                           u32 reserved, u32 type,
                                           const void *data, u32 bytes);
__declspec(dllimport) u32   RegQueryValueExW(u64 key, const u16 *name,
                                             u32 *reserved, u32 *type,
                                             void *data, u32 *bytes);
__declspec(dllimport) u32   RegCloseKey(u64 key);

/* user32 */
__declspec(dllimport) u64   RegisterClassExW(const WNDCLASSEXW *wc);
__declspec(dllimport) u64   CreateWindowExW(u32 ex_style, const u16 *cls,
                                            const u16 *title, u32 style,
                                            i32 x, i32 y, i32 w, i32 h,
                                            u64 parent, u64 menu, u64 inst,
                                            void *param);
__declspec(dllimport) i64   DefWindowProcW(u64 hwnd, u32 msg, u64 wp, i64 lp);
__declspec(dllimport) int   DestroyWindow(u64 hwnd);
__declspec(dllimport) int   ShowWindow(u64 hwnd, i32 cmd);
__declspec(dllimport) int   PeekMessageW(MSG *msg, u64 hwnd, u32 lo, u32 hi,
                                         u32 remove);
__declspec(dllimport) int   TranslateMessage(const MSG *msg);
__declspec(dllimport) i64   DispatchMessageW(const MSG *msg);
__declspec(dllimport) int   PostMessageW(u64 hwnd, u32 msg, u64 wp, i64 lp);
__declspec(dllimport) i64   SendMessageW(u64 hwnd, u32 msg, u64 wp, i64 lp);
__declspec(dllimport) u64   RegisterWindowMessageW(const u16 *name);
__declspec(dllimport) u64   FindWindowW(const u16 *cls, const u16 *title);
__declspec(dllimport) u64   FindWindowA(const char *cls, const char *title);
__declspec(dllimport) int   GetClassNameW(u64 hwnd, u16 *buf, i32 cap);
__declspec(dllimport) int   GetClassNameA(u64 hwnd, char *buf, i32 cap);
__declspec(dllimport) u32   GetWindowThreadProcessId(u64 hwnd, u32 *pid);
__declspec(dllimport) int   IsWindow(u64 hwnd);
__declspec(dllimport) u64   GetActiveWindow(void);
__declspec(dllimport) u64   GetForegroundWindow(void);
__declspec(dllimport) u32   GetSysColor(i32 index);
__declspec(dllimport) u64   LoadCursorW(u64 inst, const u16 *name);
__declspec(dllimport) u64   LoadIconW(u64 inst, const u16 *name);
__declspec(dllimport) int   SetWindowTextW(u64 hwnd, const u16 *text);
__declspec(dllimport) int   GetWindowTextW(u64 hwnd, u16 *buf, i32 cap);
__declspec(dllimport) i32   GetWindowTextLengthW(u64 hwnd);
__declspec(dllimport) u16  *CharUpperW(u16 *s);
__declspec(dllimport) u16  *CharLowerW(u16 *s);
__declspec(dllimport) u32   CharUpperBuffW(u16 *s, u32 n);
__declspec(dllimport) u32   CharLowerBuffW(u16 *s, u32 n);

/* gdi32 */
__declspec(dllimport) u64   CreateFontW(i32 h, i32 w, i32 esc, i32 ori,
                                        i32 weight, u32 italic, u32 underline,
                                        u32 strike, u32 charset, u32 outprec,
                                        u32 clipprec, u32 quality, u32 pitch,
                                        const u16 *face);
__declspec(dllimport) u64   CreateFontIndirectW(const LOGFONTW *lf);
__declspec(dllimport) int   GetObjectW(u64 h, i32 cb, void *out);
__declspec(dllimport) int   GetDeviceCaps(u64 hdc, i32 index);
__declspec(dllimport) u64   CreateCompatibleDC(u64 hdc);
__declspec(dllimport) u64   CreateCompatibleBitmap(u64 hdc, i32 w, i32 h);
__declspec(dllimport) int   DeleteDC(u64 hdc);
__declspec(dllimport) int   BitBlt(u64 dst, i32 x, i32 y, i32 w, i32 h,
                                   u64 src, i32 sx, i32 sy, u32 rop);
__declspec(dllimport) int   GetTextFaceW(u64 hdc, i32 n, u16 *face);
__declspec(dllimport) int   TextOutW(u64 hdc, i32 x, i32 y, const u16 *s,
                                     i32 cch);
__declspec(dllimport) int   GetTextExtentPoint32W(u64 hdc, const u16 *s,
                                                  i32 cch, i32 *size);
__declspec(dllimport) int   DrawTextW(u64 hdc, const u16 *s, i32 cch,
                                      RECT *r, u32 format);
__declspec(dllimport) u64   GetDC(u64 hwnd);
__declspec(dllimport) i32   ReleaseDC(u64 hwnd, u64 hdc);
__declspec(dllimport) u64   BeginPaint(u64 hwnd, PAINTSTRUCT *ps);
__declspec(dllimport) int   EndPaint(u64 hwnd, const PAINTSTRUCT *ps);
__declspec(dllimport) u64   CreateSolidBrush(u32 colorref);
__declspec(dllimport) int   FillRect(u64 hdc, const RECT *r, u64 brush);
__declspec(dllimport) u32   SetTextColor(u64 hdc, u32 colorref);
__declspec(dllimport) i32   SetBkMode(u64 hdc, i32 mode);

/* shell32 / ole32 / oleaut32 */
__declspec(dllimport) u32   SHGetKnownFolderPath(const void *guid, u32 flags,
                                                 u64 token, u16 **path);
__declspec(dllimport) int   SHGetSpecialFolderPathW(u64 hwnd, u16 *path,
                                                    i32 csidl, int create);
__declspec(dllimport) int   IsUserAnAdmin(void);
__declspec(dllimport) u32   OleInitialize(void *reserved);
__declspec(dllimport) void  OleUninitialize(void);
__declspec(dllimport) u32   CoCreateInstance(const void *clsid, void *outer,
                                             u32 ctx, const void *iid,
                                             void **out);
__declspec(dllimport) void  CoTaskMemFree(void *p);

/* imm32 / uxtheme / dwmapi / winmm */
__declspec(dllimport) u64   ImmGetContext(u64 hwnd);
__declspec(dllimport) int   ImmReleaseContext(u64 hwnd, u64 himc);
__declspec(dllimport) int   ImmGetOpenStatus(u64 himc);
__declspec(dllimport) int   ImmSetOpenStatus(u64 himc, int open);
__declspec(dllimport) u64   ImmGetDefaultIMEWnd(u64 hwnd);
__declspec(dllimport) int   ImmNotifyIME(u64 himc, u32 action, u32 index,
                                         u32 value);
__declspec(dllimport) u64   ImmAssociateContext(u64 hwnd, u64 himc);
__declspec(dllimport) int   ImmGetConversionStatus(u64 himc, u32 *conv,
                                                   u32 *sentence);
__declspec(dllimport) int   ImmSetConversionStatus(u64 himc, u32 conv,
                                                   u32 sentence);
__declspec(dllimport) int   IsAppThemed(void);
__declspec(dllimport) int   IsThemeActive(void);
__declspec(dllimport) u64   OpenThemeData(u64 hwnd, const u16 *cls);
__declspec(dllimport) int   CloseThemeData(u64 theme);
__declspec(dllimport) u32   DwmIsCompositionEnabled(int *enabled);
__declspec(dllimport) u32   DwmExtendFrameIntoClientArea(u64 hwnd,
                                                         const RECT *margins);
__declspec(dllimport) u32   DwmSetWindowAttribute(u64 hwnd, u32 attr,
                                                  const void *value,
                                                  u32 size);
__declspec(dllimport) u32   timeGetTime(void);
__declspec(dllimport) int   PlaySoundW(const u16 *name, u64 mod, u32 flags);

/* ---- tiny helpers ------------------------------------------------------- */

static u32 s_len(const char *s) {
  u32 n = 0;
  while (s[n] != 0) n++;
  return n;
}

static u32 wlen(const u16 *s) {
  u32 n = 0;
  while (s[n] != 0) n++;
  return n;
}

static void z(void *p, u32 n) {
  u8 *b = (u8 *)p;
  u32 i;
  for (i = 0; i < n; i++) b[i] = 0;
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

static int aeq(const char *a, const char *b) {
  u32 i = 0;
  while (a[i] != 0 || b[i] != 0) {
    if (a[i] != b[i]) return 0;
    i++;
  }
  return 1;
}

static void con(const char *s) {
  u32 w = 0;
  WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), s, s_len(s), &w, 0);
}

static void num(u32 v) {
  char t[12];
  u32 n = 0, i;
  if (v == 0) {
    con("0");
    return;
  }
  while (v != 0 && n < 12) {
    t[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  for (i = 0; i < n; i++) con((char[]){ t[n - 1 - i], 0 });
}

static u32 g_total;
static u32 g_fail;
static i64 g_wm_hit;
static const u16 *g_want_title;

static void check(const char *name, int ok) {
  g_total++;
  con("[WPS] ");
  con(ok ? "PASS " : "FAIL ");
  con(name);
  con("\n");
  if (!ok) g_fail++;
}

/* ---- window procedure (Unicode) ---------------------------------------- */

static i64 WndProcW(u64 hwnd, u32 msg, u64 wp, i64 lp) {
  switch (msg) {
  case 0x000Fu: { /* WM_PAINT */
    PAINTSTRUCT ps;
    RECT r;
    u64 hdc;

    z(&ps, (u32)sizeof(ps));
    hdc = BeginPaint(hwnd, &ps);
    if (hdc != 0) {
      r.left = 16; r.top = 16; r.right = 560; r.bottom = 220;
      FillRect(hdc, &r, CreateSolidBrush(0x00FFFFFFu));
      SetBkMode(hdc, 1);
      SetTextColor(hdc, 0x00202020u);
      TextOutW(hdc, 28, 28, (const u16 *)L"WPS Office 兼容层 · 中文测试",
               (i32)wlen((const u16 *)L"WPS Office 兼容层 · 中文测试"));
      r.left = 28; r.top = 64; r.right = 540; r.bottom = 150;
      DrawTextW(hdc, (const u16 *)L"文字处理 / 表格 / 演示", -1, &r, 0);
      EndPaint(hwnd, &ps);
    }
    return 0;
  }
  case 0x0407u: /* WM_USER + 7 */
    g_wm_hit = (i64)wp;
    return 0x55;
  case 0x0010u: /* WM_CLOSE */
  case 0x0002u: /* WM_DESTROY */
    DestroyWindow(hwnd);
    return 0;
  default:
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

/* ---- test groups -------------------------------------------------------- */

static void test_locale(void) {
  u16 buf[64];
  char abuf[64];
  u16 types[8];
  u32 n;

  check("GetUserDefaultUILanguage", GetUserDefaultUILanguage() != 0u);
  check("GetSystemDefaultUILanguage", GetSystemDefaultUILanguage() != 0u);
  check("GetSystemDefaultLangID", GetSystemDefaultLangID() != 0u);

  z(buf, sizeof(buf));
  n = GetLocaleInfoW(0x0804u, 0x0002u, buf, 64); /* LOCALE_SLANGUAGE */
  check("GetLocaleInfoW zh-CN native name", n > 0u && wcontains(buf, (const u16 *)L"中文"));

  z(buf, sizeof(buf));
  n = GetLocaleInfoW(0x0409u, 0x0014u, buf, 64); /* LOCALE_SCURRENCY */
  check("GetLocaleInfoW en-US currency", n > 0u && weq(buf, (const u16 *)L"$"));

  z(abuf, sizeof(abuf));
  n = GetLocaleInfoA(0x0804u, 0x0014u, abuf, 64);
  check("GetLocaleInfoA zh-CN currency UTF-8", n > 0u && aeq(abuf, "¥"));

  z(buf, sizeof(buf));
  n = GetLocaleInfoW(0x0804u, 0x0001u | LOCALE_RETURN_NUMBER, buf, 64);
  check("GetLocaleInfoW numeric LCID", n == 2u && buf[0] == 0x0804u);

  z(buf, sizeof(buf));
  n = GetLocaleInfoW(0x0804u, 0x0059u, buf, 64); /* SISO639LANGNAME */
  check("GetLocaleInfoW ISO639", n > 0u && weq(buf, (const u16 *)L"zh"));

  types[0] = 0; types[1] = 0; types[2] = 0;
  check("GetStringTypeW mixed string",
        GetStringTypeW(1u, (const u16 *)L"A中1", 3, types) != 0 &&
        (types[0] & 0x0100u) != 0u && (types[1] & 0x0100u) != 0u &&
        (types[2] & 0x0004u) != 0u && (types[2] & 0x0080u) != 0u);

  check("IsValidLocale", IsValidLocale(0x0804u, 0) != 0 &&
                         IsValidLocale(0x0409u, 0) != 0 &&
                         IsValidLocale(0x1234u, 0) == 0);
}

static void test_chars_and_gdi(void) {
  u16 s[32];
  const u16 *src = (const u16 *)L"Wps中文ab";
  u32 i;
  LOGFONTW lf;
  u64 font, font2, dc, memdc, bmp;
  i32 size[2];
  u16 face[64];

  for (i = 0; i <= wlen(src); i++) s[i] = src[i];
  check("CharUpperW", CharUpperW(s) == s && weq(s, (const u16 *)L"WPS中文AB"));
  CharLowerW(s);
  check("CharLowerW", weq(s, (const u16 *)L"wps中文ab"));
  check("CharUpperBuffW", CharUpperBuffW(s, 3) == 3u &&
                           weq(s, (const u16 *)L"WPS中文ab"));
  check("CharLowerBuffW", CharLowerBuffW(s, 3) == 3u &&
                           weq(s, (const u16 *)L"wps中文ab"));

  font = CreateFontW(-16, 0, 0, 0, 400, 0, 0, 0, 1, 0, 0, 0, 0,
                     (const u16 *)L"Microsoft YaHei");
  check("CreateFontW", font != 0u);
  z(&lf, (u32)sizeof(lf));
  lf.lfHeight = -16;
  lf.lfWeight = 400;
  font2 = CreateFontIndirectW(&lf);
  check("CreateFontIndirectW", font2 != 0u);
  z(&lf, (u32)sizeof(lf));
  check("GetObjectW(LOGFONTW)", GetObjectW(font, 92, &lf) == 92 &&
                                 lf.lfHeight == -16 && lf.lfWeight == 400);

  dc = GetDC(0);
  check("GetDeviceCaps LOGPIXELSX", GetDeviceCaps(dc, 88) == 96);
  memdc = CreateCompatibleDC(dc);
  bmp = CreateCompatibleBitmap(dc, 64, 32);
  check("CreateCompatibleDC/Bitmap", memdc != 0u && bmp != 0u);
  check("BitBlt", BitBlt(memdc, 0, 0, 16, 16, dc, 0, 0, 0x00CC0020u) != 0);
  check("DeleteDC", DeleteDC(memdc) != 0);
  z(face, sizeof(face));
  check("GetTextFaceW", GetTextFaceW(dc, 64, face) > 0 &&
                        wcontains(face, (const u16 *)L"Microsoft YaHei"));
  size[0] = size[1] = 0;
  check("GetTextExtentPoint32W", GetTextExtentPoint32W(dc,
        (const u16 *)L"中文", 2, size) != 0 && size[0] > 0 && size[1] == 16);
  ReleaseDC(0, dc);
}

static void test_shell_ole_and_registry(void) {
  static const u8 k_local[16] = {
    0x85, 0x27, 0xB3, 0xF1, 0xBA, 0x6F, 0xCF, 0x4F,
    0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91
  };
  static const u8 k_docs[16] = {
    0xD0, 0x9A, 0xD3, 0xFD, 0x8F, 0x23, 0xAF, 0x46,
    0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7
  };
  u16 *path = 0;
  u16 special[260];
  u32 hr;
  void *unk = (void *)0x1;
  u64 hk = 0;
  u32 disp = 0, type = 0, bytes = 0;
  u16 rbuf[128];
  const u16 *val = (const u16 *)L"C:\\Users\\alice\\AppData\\Local\\Kingsoft\\WPS Office";

  hr = SHGetKnownFolderPath(k_local, 0, 0, &path);
  check("SHGetKnownFolderPath LocalAppData",
        hr == S_OK && path != 0 && wcontains(path, (const u16 *)L"AppData\\Local"));
  CoTaskMemFree(path);

  path = 0;
  hr = SHGetKnownFolderPath(k_docs, 0, 0, &path);
  check("SHGetKnownFolderPath Documents",
        hr == S_OK && path != 0 && weq(path, (const u16 *)L"C:\\Users\\alice\\Documents"));
  CoTaskMemFree(path);

  z(special, sizeof(special));
  check("SHGetSpecialFolderPathW ProgramFilesX86",
        SHGetSpecialFolderPathW(0, special, 0x2Au, 0) != 0 &&
        weq(special, (const u16 *)L"C:\\Program Files (x86)"));
  check("IsUserAnAdmin", IsUserAnAdmin() != 0);

  check("OleInitialize", OleInitialize(0) == S_OK);
  hr = CoCreateInstance(0, 0, 1, 0, &unk);
  check("CoCreateInstance fallback", hr == REGDB_E_CLASSNOTREG && unk == 0);
  OleUninitialize();

  check("RegCreateKeyExW Kingsoft WPS path",
        RegCreateKeyExW(HKEY_CURRENT_USER,
                        (const u16 *)L"Software\\Kingsoft\\Office\\6.0\\Common",
                        0, 0, 0, KEY_ALL_ACCESS, 0, &hk, &disp) == 0 && hk != 0);
  if (hk != 0) {
    check("RegSetValueExW InstallRoot",
          RegSetValueExW(hk, (const u16 *)L"InstallRoot", 0, REG_SZ,
                         val, (wlen(val) + 1u) * 2u) == 0);
    z(rbuf, sizeof(rbuf));
    bytes = sizeof(rbuf);
    check("RegQueryValueExW InstallRoot",
          RegQueryValueExW(hk, (const u16 *)L"InstallRoot", 0, &type,
                           rbuf, &bytes) == 0 && type == REG_SZ && weq(rbuf, val));
    RegCloseKey(hk);
  }
}

static void test_window_and_imm(void) {
  WNDCLASSEXW wc;
  MSG msg;
  u64 hwnd, m1, m2, msg_a, msg_b, cur;
  u16 cls[64], title[64], out[64];
  char acls[64];
  u32 pid = 0, tid = 0, conv = 0, sent = 0, i;
  u64 ime, old;
  int enabled = 0, themed = 0;
  RECT margins;
  u32 attr = 1;

  z(&wc, (u32)sizeof(wc));
  wc.cbSize = (u32)sizeof(wc);
  wc.lpfnWndProc = (u64)&WndProcW;
  wc.hbrBackground = 0xFF000000u | 0x00FFFFFFu;
  wc.lpszClassName = (u64)(const u16 *)L"WpsOfficeUnicodeClass";
  check("RegisterClassExW", RegisterClassExW(&wc) != 0u);

  g_want_title = (const u16 *)L"WPS Office 文字处理";
  hwnd = CreateWindowExW(0, (const u16 *)L"WpsOfficeUnicodeClass",
                         g_want_title, 0, 180, 140, 620, 300, 0, 0, 0, 0);
  check("CreateWindowExW", hwnd != 0u);
  if (hwnd == 0u) return;
  ShowWindow(hwnd, 1);

  z(cls, sizeof(cls));
  check("GetClassNameW", GetClassNameW(hwnd, cls, 64) > 0 &&
                         weq(cls, (const u16 *)L"WpsOfficeUnicodeClass"));
  z(acls, sizeof(acls));
  check("GetClassNameA", GetClassNameA(hwnd, acls, 64) > 0 &&
                         aeq(acls, "WpsOfficeUnicodeClass"));
  z(title, sizeof(title));
  check("GetWindowTextW initial", GetWindowTextW(hwnd, title, 64) ==
                                  wlen(g_want_title) && weq(title, g_want_title));
  check("GetWindowTextLengthW", GetWindowTextLengthW(hwnd) == (i32)wlen(g_want_title));
  check("SetWindowTextW",
        SetWindowTextW(hwnd, (const u16 *)L"WPS 中文标题") != 0);
  z(out, sizeof(out));
  check("GetWindowTextW updated",
        GetWindowTextW(hwnd, out, 64) > 0 &&
        weq(out, (const u16 *)L"WPS 中文标题"));

  check("FindWindowW", FindWindowW((const u16 *)L"WpsOfficeUnicodeClass",
                                   (const u16 *)L"WPS 中文标题") == hwnd);
  check("FindWindowA class only",
        FindWindowA("WpsOfficeUnicodeClass", 0) == hwnd);
  check("IsWindow", IsWindow(hwnd) != 0 && IsWindow(0x12345678u) == 0);

  tid = GetWindowThreadProcessId(hwnd, &pid);
  check("GetWindowThreadProcessId", tid != 0u && pid != 0u);

  m1 = RegisterWindowMessageW((const u16 *)L"WpsOfficeShellNotify");
  m2 = RegisterWindowMessageW((const u16 *)L"WpsOfficeShellNotify");
  msg_a = RegisterWindowMessageW((const u16 *)L"WpsOfficeOtherNotify");
  check("RegisterWindowMessageW", m1 != 0u && m1 == m2 && m1 != msg_a);

  check("GetSysColor", GetSysColor(5) == 0x00FFFFFFu &&
                       GetSysColor(8) == 0x00000000u);
  check("LoadCursorW/LoadIconW",
        LoadCursorW(0, (const u16 *)32512) != 0u &&
        LoadIconW(0, (const u16 *)32512) != 0u);

  /* Pump WM_CREATE/WM_PAINT through the W message path. */
  for (i = 0; i < 8u; i++) {
    if (!PeekMessageW(&msg, 0, 0, 0, 1)) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  g_wm_hit = 0;
  check("PostMessageW", PostMessageW(hwnd, 0x0407u, 0x1234u, 0) != 0);
  for (i = 0; i < 8u; i++) {
    if (!PeekMessageW(&msg, 0, 0, 0, 1)) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  check("PeekMessageW/DispatchMessageW WndProc", g_wm_hit == 0x1234);
  check("DefWindowProcW", DefWindowProcW(hwnd, 0x0408u, 0, 0) == 0);

  cur = GetActiveWindow();
  check("GetActiveWindow/GetForegroundWindow",
        GetForegroundWindow() == cur);

  ime = ImmGetContext(hwnd);
  check("ImmGetContext", ime != 0u);
  if (ime != 0u) {
    check("ImmGetOpenStatus", ImmGetOpenStatus(ime) != 0);
    ImmSetOpenStatus(ime, 0);
    check("ImmSetOpenStatus close", ImmGetOpenStatus(ime) == 0);
    ImmSetOpenStatus(ime, 1);
    check("ImmGetDefaultIMEWnd", ImmGetDefaultIMEWnd(hwnd) == hwnd);
    old = ImmAssociateContext(hwnd, ime);
    check("ImmAssociateContext", old != 0u);
    conv = 0;
    sent = 1;
    check("ImmGetConversionStatus",
          ImmGetConversionStatus(ime, &conv, &sent) != 0 && sent == 0);
    check("ImmSetConversionStatus", ImmSetConversionStatus(ime, 0x401u, 0) != 0);
    check("ImmNotifyIME", ImmNotifyIME(ime, 5u, 0, 0) != 0);
    check("ImmReleaseContext", ImmReleaseContext(hwnd, ime) != 0);
  }

  themed = IsAppThemed();
  check("uxtheme active", themed && IsThemeActive() &&
                          OpenThemeData(hwnd, (const u16 *)L"WINDOW") != 0u);
  check("CloseThemeData",
        CloseThemeData(OpenThemeData(hwnd, (const u16 *)L"WINDOW")) == 0);
  enabled = 0;
  check("DwmIsCompositionEnabled",
        DwmIsCompositionEnabled(&enabled) == S_OK && enabled == 1);
  margins.left = margins.top = margins.right = margins.bottom = 0;
  check("DwmExtendFrameIntoClientArea",
        DwmExtendFrameIntoClientArea(hwnd, &margins) == S_OK);
  check("DwmSetWindowAttribute",
        DwmSetWindowAttribute(hwnd, 20u, &attr, 4u) == S_OK);

  check("timeGetTime", timeGetTime() <= timeGetTime());
  check("PlaySoundW", PlaySoundW(0, 0, 0) != 0);
}

void novus_win32_main(void) {
  test_locale();
  test_chars_and_gdi();
  test_shell_ole_and_registry();
  test_window_and_imm();

  con("[WPS] ");
  con(g_fail == 0u ? "ALL PASS " : "FAILURES ");
  num(g_total - g_fail);
  con("/");
  num(g_total);
  con("\n");
  ExitProcess(g_fail == 0u ? 0u : 1u);
}
