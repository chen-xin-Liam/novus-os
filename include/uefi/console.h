/**
 * Novus OS - minimal firmware console output shared by the bring-up ports.
 *
 * Every non-x86 port talks to the same EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL and
 * every one of them used to carry its own copy of these two helpers. Keeping
 * one copy means a fix - such as the carriage returns below - lands on all
 * ports at once.
 */

#ifndef NOVUS_UEFI_CONSOLE_H
#define NOVUS_UEFI_CONSOLE_H

#include "uefi.h"

/* Serial consoles and the firmware's own text protocol both need a carriage
 * return before the line feed. Printing a bare '\n' leaves the cursor in the
 * column it was in, which is what turns a port's output into the staircase
 * seen when only "\n" is emitted over a terminal. */
static inline VOID uefi_con_put(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con,
                                const char                      *s) {
  CHAR16 buf[256];
  UINT32 src = 0; /* index into s */
  UINT32 n   = 0; /* index into buf */

  if (con == 0 || con->OutputString == 0) {
    return;
  }
  /* Two keys deep: a '\n' expands to "\r\n", and both must land in the same
   * buffer. Flush early enough that the expansion can never overrun it. */
  while (s[src] != '\0') {
    if (s[src] == '\n') {
      buf[n++] = (CHAR16)'\r';
      buf[n++] = (CHAR16)'\n';
    } else {
      buf[n++] = (CHAR16)(UINT8)s[src];
    }
    src++;
    if (n >= 250u) {
      buf[n] = 0;
      con->OutputString(con, buf);
      n = 0;
    }
  }
  if (n != 0u) {
    buf[n] = 0;
    con->OutputString(con, buf);
  }
}

/* Fixed-width hexadecimal, so columns line up between reads. */
static inline VOID uefi_con_put_hex(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con,
                                    UINT64                           v) {
  static const char digits[] = "0123456789ABCDEF";
  CHAR16            buf[19];
  UINT32            i;

  for (i = 0u; i < 16u; i++) {
    buf[15u - i] = (CHAR16)(UINT8)digits[v & 0xFu];
    v >>= 4;
  }
  buf[16] = 0;
  if (con != 0 && con->OutputString != 0) {
    con->OutputString(con, buf);
  }
}

/* Decimal, for values a person reads rather than compares (MiB of RAM). */
static inline VOID uefi_con_put_dec(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con,
                                    UINT64                           v) {
  CHAR16 buf[24];
  UINT32 i = 0;
  UINT32 out;

  if (con == 0 || con->OutputString == 0) {
    return;
  }
  if (v == 0u) {
    buf[i++] = (CHAR16)'0';
  }
  while (v != 0u && i < 20u) {
    buf[i++] = (CHAR16)('0' + (UINT8)(v % 10u));
    v /= 10u;
  }
  for (out = 0; out < i / 2u; out++) {
    CHAR16 t = buf[out];

    buf[out]          = buf[i - 1u - out];
    buf[i - 1u - out] = t;
  }
  buf[i] = 0;
  con->OutputString(con, buf);
}

#endif /* NOVUS_UEFI_CONSOLE_H */
