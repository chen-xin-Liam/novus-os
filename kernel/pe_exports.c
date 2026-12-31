/**
 * Novus OS - PE export directory lookup.
 *
 * Reads only the fields it needs through the supplied callback, validates
 * every table index and RVA against the directory limits, and never trusts a
 * count or offset taken from the image.
 */

#include "pe_exports.h"
#include <stddef.h>

#define PE_EXPORT_DIR_SIZE 40u

static void pe_zero(void *p, UINT32 n) {
  UINT8 *b = (UINT8 *)p;

  while (n-- > 0u) {
    *b++ = 0u;
  }
}

static UINT16 pe_x16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 pe_x32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static int pe_fetch_at(const pe_fetch_t *img, UINT32 rva, void *buf,
                       UINT32 len) {
  return img->read(img->ctx, img->base + (UINT64)rva, buf, len);
}

static int pe_fetch_cstr(const pe_fetch_t *img, UINT32 rva, char *out,
                         UINT32 cap) {
  UINT32 i;

  if (cap == 0u) {
    return -1;
  }
  for (i = 0u; i + 1u < cap; i++) {
    UINT8 c = 0u;

    if (pe_fetch_at(img, rva + i, &c, 1u) != 0) {
      out[0] = '\0';
      return -1;
    }
    out[i] = (char)c;
    if (c == 0u) {
      return 0;
    }
  }
  out[cap - 1u] = '\0';
  return -1;
}

static int pe_name_eq(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (*a != *b) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == *b;
}

int pe_export_find(const pe_fetch_t *img, UINT32 dir_rva, UINT32 dir_size,
                   const char *name, UINT32 ordinal, int by_ordinal,
                   pe_export_result_t *out) {
  UINT8  d[PE_EXPORT_DIR_SIZE];
  UINT32 ord_base;
  UINT32 nfuncs;
  UINT32 nnames;
  UINT32 funcs_rva;
  UINT32 names_rva;
  UINT32 ords_rva;
  UINT32 i;
  UINT32 func_rva = 0u;
  UINT32 resolved_ord = 0u;

  if (img == NULL || img->read == NULL || out == NULL || dir_rva == 0u) {
    return PE_EXPORT_NOTFOUND;
  }
  pe_zero(out, sizeof(*out));
  if (pe_fetch_at(img, dir_rva, d, sizeof(d)) != 0) {
    return PE_EXPORT_BAD;
  }
  ord_base = pe_x32(d + 16);
  nfuncs = pe_x32(d + 20);
  nnames = pe_x32(d + 24);
  funcs_rva = pe_x32(d + 28);
  names_rva = pe_x32(d + 32);
  ords_rva = pe_x32(d + 36);
  if (nfuncs > PE_EXPORT_MAX_FUNCTIONS || nnames > PE_EXPORT_MAX_NAMES) {
    return PE_EXPORT_BAD;
  }

  if (by_ordinal) {
    UINT32 idx;
    UINT8  raw_func[4];

    if (ordinal < ord_base) {
      return PE_EXPORT_NOTFOUND;
    }
    idx = ordinal - ord_base;
    if (idx >= nfuncs) {
      return PE_EXPORT_NOTFOUND;
    }
    if (pe_fetch_at(img, funcs_rva + idx * 4u, raw_func, 4u) != 0) {
      return PE_EXPORT_BAD;
    }
    func_rva = pe_x32(raw_func);
    if (func_rva == 0u) {
      return PE_EXPORT_NOTFOUND;
    }
    resolved_ord = ordinal;
  } else {
    int found = 0;

    if (name == NULL || name[0] == '\0' || nnames == 0u) {
      return PE_EXPORT_NOTFOUND;
    }
    for (i = 0u; i < nnames; i++) {
      UINT8  raw_name_rva[4];
      UINT32 name_rva;
      char   exp_name[PE_EXPORT_NAME_MAX];
      UINT8  raw_ord[2];
      UINT16 ord_index;

      if (pe_fetch_at(img, names_rva + i * 4u, raw_name_rva, 4u) != 0) {
        return PE_EXPORT_BAD;
      }
      name_rva = pe_x32(raw_name_rva);
      if (pe_fetch_cstr(img, name_rva, exp_name, sizeof(exp_name)) != 0) {
        return PE_EXPORT_BAD;
      }
      if (!pe_name_eq(exp_name, name)) {
        continue;
      }
      if (pe_fetch_at(img, ords_rva + i * 2u, raw_ord, 2u) != 0) {
        return PE_EXPORT_BAD;
      }
      ord_index = pe_x16(raw_ord);
      if ((UINT32)ord_index >= nfuncs) {
        return PE_EXPORT_BAD;
      }
      if (pe_fetch_at(img, funcs_rva + (UINT32)ord_index * 4u, raw_name_rva,
                      4u) != 0) {
        return PE_EXPORT_BAD;
      }
      func_rva = pe_x32(raw_name_rva);
      if (func_rva == 0u) {
        return PE_EXPORT_NOTFOUND;
      }
      resolved_ord = ord_base + (UINT32)ord_index;
      found = 1;
      break;
    }
    if (!found) {
      return PE_EXPORT_NOTFOUND;
    }
  }

  if (dir_size != 0u && func_rva >= dir_rva &&
      func_rva - dir_rva < dir_size) {
    if (pe_fetch_cstr(img, func_rva, out->forwarder,
                      sizeof(out->forwarder)) != 0) {
      return PE_EXPORT_BAD;
    }
    out->ordinal = resolved_ord;
    return PE_EXPORT_FORWARDED;
  }
  out->rva = func_rva;
  out->ordinal = resolved_ord;
  return PE_EXPORT_OK;
}
