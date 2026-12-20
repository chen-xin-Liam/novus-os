/**
 * Novus OS - debug-image crash dump interface.
 *
 * Only compiled into DEBUG=1 images. On a fatal stop it writes a small
 * bundle to a FAT32 volume whose GPT partition name or volume label is
 * exactly DEBUG_FAT32. Nothing is written in release images.
 */
#ifndef NOVUS_DEBUG_DUMP_H
#define NOVUS_DEBUG_DUMP_H

#include "kernel.h"

typedef struct {
  UINT32 code;
  UINT32 vector;
  UINT64 errcode;
  int has_exception;
  const char *short_name;
} debug_dump_bsod_t;

#if NOVUS_DEBUG_DUMP

/* Capture the bundle once. Safe from a fault handler with interrupts off:
 * no allocation, no heap, no IPC, no scheduler primitives. Storage I/O is
 * polling-only and the volume is selected by an exact name match. */
void debug_dump_capture(const debug_dump_bsod_t *info);
void debug_dump_panic(const char *code, const char *detail);

#else

static inline void debug_dump_capture(const debug_dump_bsod_t *info) {
  (void)info;
}
static inline void debug_dump_panic(const char *code, const char *detail) {
  (void)code;
  (void)detail;
}

#endif

#endif /* NOVUS_DEBUG_DUMP_H */
