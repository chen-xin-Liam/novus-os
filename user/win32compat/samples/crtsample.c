/*
 * Novus OS - Win32 compatibility sample: unmodified MinGW CRT program.
 *
 * Unlike the other samples this one is not -nostdlib: it links against the
 * cross toolchain's default msvcrt startup, enters through mainCRTStartup and
 * uses printf/snprintf/malloc from msvcrt.dll. It exercises the CRT imports
 * (__getmainargs, __initenv, _commode, _fmode, _iob_func, __stdio_common_*
 * and the printf/string family) that kernel/pe.c and kernel/win32.c resolve
 * from the built-in table and the fixed WIN32_DATA_VA block.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned int cp,
                                                         unsigned int flags,
                                                         const char *src,
                                                         int src_bytes,
                                                         wchar_t *dst,
                                                         int dst_wchars);
__declspec(dllimport) int __stdcall WideCharToMultiByte(unsigned int cp,
                                                         unsigned int flags,
                                                         const wchar_t *src,
                                                         int src_wchars,
                                                         char *dst,
                                                         int dst_bytes,
                                                         const char *defchar,
                                                         int *used_default);

static int str_ok;
static int utf_ok;

int main(int argc, char **argv) {
  char  buf[128];
  char *heap;
  int   n;

  printf("crtsample: printf/argc=%d\n", argc);
  if (argc > 0 && argv != NULL && argv[0] != NULL) {
    printf("crtsample: argv0=%s\n", argv[0]);
  }
  n = snprintf(buf, sizeof(buf), "%s:%d:%04x", "fmt", 42, 0xBEEFu);
  printf("crtsample: snprintf=%s len=%d\n", buf, n);
  str_ok = (strlen(buf) == (size_t)n) &&
           (strcmp("abc", "abc") == 0) && (strncmp("abcdef", "abcxyz", 3) == 0);
  printf("crtsample: string=%s\n", str_ok ? "ok" : "bad");
  heap = (char *)malloc(64);
  if (heap != NULL) {
    strcpy(heap, "heap-ok");
    printf("crtsample: malloc=%s strtol=%ld\n", heap, strtol("-123", NULL, 10));
    free(heap);
  } else {
    printf("crtsample: malloc=fail\n");
  }
  {
    static const char  utf8[] = "\xE4\xB8\xAD\xE6\x96\x87"; /* 中文 */
    wchar_t wbuf[32];
    char    back[64];
    int     wn = MultiByteToWideChar(65001u, 0u, utf8, -1, wbuf, 32);
    int     bn = WideCharToMultiByte(65001u, 0u, wbuf, -1, back,
                                     (int)sizeof(back), NULL, NULL);

    utf_ok = (wn == 3) && (bn == 7) && (strcmp(back, utf8) == 0);
    printf("crtsample: utf8-roundtrip=%s\n", utf_ok ? "ok" : "bad");
    printf("crtsample: utf8=%s\n", back);
  }
  printf("crtsample: u=%u X=%X pct=%%\n", 4000000000u, 0x1234u);
  return (str_ok && utf_ok && n > 0) ? 0 : 1;
}
