/**
 * Novus OS - PE export directory lookup, shared by the loader and host tests.
 *
 * The lookup works through a read callback rather than a flat pointer so the
 * kernel can walk a mapped user image page by page and a host unit test can
 * feed a synthetic byte array through the same code.
 */

#ifndef NOVUS_PE_EXPORTS_H
#define NOVUS_PE_EXPORTS_H

#include "uefi.h"

#define PE_EXPORT_OK        0
#define PE_EXPORT_NOTFOUND  (-1)
#define PE_EXPORT_BAD       (-2)
#define PE_EXPORT_FORWARDED 1

#define PE_EXPORT_NAME_MAX      128u
#define PE_EXPORT_FORWARD_MAX   96u
#define PE_EXPORT_MAX_NAMES     4096u
#define PE_EXPORT_MAX_FUNCTIONS 65536u

typedef int (*pe_fetch_fn)(void *ctx, UINT64 va, void *buf, UINT32 len);

typedef struct {
  void        *ctx;
  pe_fetch_fn  read;
  UINT64       base;
} pe_fetch_t;

typedef struct {
  UINT32 rva;                            /* function RVA (non-forwarded) */
  UINT32 ordinal;                        /* resolved export ordinal */
  char   forwarder[PE_EXPORT_FORWARD_MAX]; /* "DLL.Func" when forwarded */
} pe_export_result_t;

/* Look up one export by name (by_ordinal == 0) or ordinal (by_ordinal != 0).
 * Returns PE_EXPORT_OK with rva/ordinal filled, PE_EXPORT_FORWARDED with the
 * forwarder string filled, PE_EXPORT_NOTFOUND, or PE_EXPORT_BAD for a
 * malformed export directory. Bounds are capped so a malformed image cannot
 * drive an unbounded walk. */
int pe_export_find(const pe_fetch_t *img, UINT32 dir_rva, UINT32 dir_size,
                   const char *name, UINT32 ordinal, int by_ordinal,
                   pe_export_result_t *out);

#endif /* NOVUS_PE_EXPORTS_H */
