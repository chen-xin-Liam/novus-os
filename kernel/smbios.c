/**
 * Novus OS - SMBIOS / DMI parser (pure, host-testable).
 *
 * Supports the legacy 32-bit '_SM_' entry point, the 64-bit '_SM3_' entry
 * point, and direct structure tables (UEFI SMBIOS_TABLE_GUID). Only the
 * structure types the system information page displays are decoded:
 * Type 0 (BIOS), Type 1 (System), Type 2 (Baseboard) and Type 17 (Memory
 * Device). Every access is bounded by the caller-supplied buffer length.
 */

#include "smbios.h"

static UINT64 sm_le64(const UINT8 *p) {
  UINT64 v = 0u;
  UINT32 i;

  for (i = 0; i < 8u; i++) {
    v |= (UINT64)p[i] << (8u * i);
  }
  return v;
}

static UINT32 sm_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) |
         ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT16 sm_le16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static int sm_anchor(const UINT8 *p, UINT32 len, const char *sig, UINT32 n) {
  UINT32 i;

  if (len < n) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (p[i] != (UINT8)sig[i]) {
      return 0;
    }
  }
  return 1;
}

static int sm_checksum_ok(const UINT8 *p, UINT32 len) {
  UINT8 sum = 0u;
  UINT32 i;

  for (i = 0; i < len; i++) {
    sum = (UINT8)(sum + p[i]);
  }
  return sum == 0u ? 1 : 0;
}

static void sm_zero(void *dst, UINT32 n) {
  UINT8 *p = (UINT8 *)dst;
  UINT32 i;

  for (i = 0; i < n; i++) {
    p[i] = 0u;
  }
}

/* Copy a raw SMBIOS string with leading/trailing blanks removed and control
 * bytes replaced by spaces; the destination is always NUL-terminated. */
static void sm_copy_str(char *dst, UINT32 cap, const UINT8 *src, UINT32 slen) {
  UINT32 start = 0u;
  UINT32 end = slen;
  UINT32 n = 0u;

  if (cap == 0u) {
    return;
  }
  while (start < end && (src[start] == ' ' || src[start] == '\t' ||
                         src[start] == '\0')) {
    start++;
  }
  while (end > start && (src[end - 1u] == ' ' || src[end - 1u] == '\t' ||
                         src[end - 1u] == '\0')) {
    end--;
  }
  while (start < end && n + 1u < cap) {
    UINT8 c = src[start++];

    if (c == 0u) {
      break;
    }
    if (c < 0x20u || c == 0x7Fu) {
      c = ' ';
    }
    dst[n++] = (char)c;
  }
  dst[n] = '\0';
}

/* Locate string `index` (1-based) in the string area starting at
 * `str_off`. Returns 1 and the byte range on success. */
static int sm_string_at(const UINT8 *table, UINT32 len, UINT32 str_off,
                        UINT32 index, const UINT8 **out, UINT32 *out_len) {
  UINT32 p = str_off;
  UINT32 cur = 1u;

  if (index == 0u) {
    return 0;
  }
  while (p < len) {
    UINT32 start = p;
    UINT32 slen;

    while (p < len && table[p] != 0u) {
      p++;
    }
    if (p >= len) {
      return 0;
    }
    slen = p - start;
    if (cur == index) {
      *out = table + start;
      *out_len = slen;
      return 1;
    }
    p++; /* consume this string's NUL */
    if (p >= len || table[p] == 0u) {
      break; /* double NUL = end of string table */
    }
    cur++;
  }
  return 0;
}

static void sm_field(char *dst, UINT32 cap, const UINT8 *table, UINT32 len,
                     UINT32 str_off, UINT32 index) {
  const UINT8 *s = 0;
  UINT32 slen = 0u;

  if (cap != 0u) {
    dst[0] = '\0';
  }
  if (sm_string_at(table, len, str_off, index, &s, &slen)) {
    sm_copy_str(dst, cap, s, slen);
  }
}

/* Advance past the formatted area and its double-NUL terminated string
 * block. Returns 0 when the structure or its terminator is truncated. */
static int sm_next_struct(const UINT8 *table, UINT32 len, UINT32 off,
                          UINT32 *next) {
  UINT32 flen;
  UINT32 p;
  UINT32 end;

  if (off > len || len - off < 4u) {
    return 0;
  }
  flen = table[off + 1u];
  if (flen < 4u || flen > len - off) {
    return 0;
  }
  p = off + flen;
  end = len;
  while (p < end) {
    if (table[p] == 0u) {
      if (p + 1u >= end) {
        return 0;
      }
      if (table[p + 1u] == 0u) {
        *next = p + 2u;
        return 1;
      }
    }
    p++;
  }
  return 0;
}

void smbios_info_reset(smbios_info_t *out) {
  if (out != 0) {
    sm_zero(out, (UINT32)sizeof(*out));
  }
}

int smbios_decode_entry(const UINT8 *buf, UINT32 len, UINT64 *table_phys,
                        UINT32 *table_size, UINT8 *source, UINT8 *major,
                        UINT8 *minor) {
  UINT8 elen;

  if (table_phys != 0) {
    *table_phys = 0u;
  }
  if (table_size != 0) {
    *table_size = 0u;
  }
  if (source != 0) {
    *source = SMBIOS_SOURCE_NONE;
  }
  if (major != 0) {
    *major = 0u;
  }
  if (minor != 0) {
    *minor = 0u;
  }
  if (buf == 0) {
    return -1;
  }
  if (sm_anchor(buf, len, "_SM3_", 5u)) {
    if (len < 0x18u) {
      return -1;
    }
    elen = buf[6];
    if (elen < 0x18u || (UINT32)elen > len) {
      return -1;
    }
    if (!sm_checksum_ok(buf, (UINT32)elen)) {
      return -1;
    }
    if (sm_le64(buf + 16u) == 0u) {
      return -1;
    }
    if (table_phys != 0) {
      *table_phys = sm_le64(buf + 16u);
    }
    if (table_size != 0) {
      *table_size = sm_le32(buf + 12u);
    }
    if (source != 0) {
      *source = SMBIOS_SOURCE_V3_ENTRY;
    }
    if (major != 0) {
      *major = buf[7];
    }
    if (minor != 0) {
      *minor = buf[8];
    }
    return 0;
  }
  if (sm_anchor(buf, len, "_SM_", 4u)) {
    UINT32 addr;

    if (len < 0x1Fu) {
      return -1;
    }
    elen = buf[5];
    if (elen < 0x1Fu || (UINT32)elen > len) {
      return -1;
    }
    if (!sm_checksum_ok(buf, (UINT32)elen)) {
      return -1;
    }
    addr = sm_le32(buf + 0x13u);
    if (addr == 0u) {
      return -1;
    }
    if (table_phys != 0) {
      *table_phys = (UINT64)addr;
    }
    if (table_size != 0) {
      *table_size = (UINT32)sm_le16(buf + 0x11u);
    }
    if (source != 0) {
      *source = SMBIOS_SOURCE_LEGACY;
    }
    if (major != 0) {
      *major = buf[6];
    }
    if (minor != 0) {
      *minor = buf[7];
    }
    return 0;
  }
  return -1;
}

int smbios_scan(const UINT8 *buf, UINT32 len, UINT64 *table_phys,
                UINT32 *table_size, UINT8 *source, UINT8 *major,
                UINT8 *minor) {
  UINT32 off;

  if (buf == 0) {
    return -1;
  }
  for (off = 0u; off + 5u <= len; off += 16u) {
    if (!sm_anchor(buf + off, len - off, "_SM3_", 5u) &&
        !sm_anchor(buf + off, len - off, "_SM_", 4u)) {
      continue;
    }
    if (smbios_decode_entry(buf + off, len - off, table_phys, table_size,
                            source, major, minor) == 0) {
      return 0;
    }
  }
  return -1;
}

int smbios_parse_table(const UINT8 *table, UINT32 len, smbios_info_t *out) {
  UINT32 off = 0u;
  UINT32 next = 0u;
  int    count = 0;

  if (table == 0 || out == 0) {
    return 0;
  }
  while (off + 4u <= len && count < 512) {
    UINT8  type = table[off];
    UINT8  flen = table[off + 1u];
    UINT32 str_off;

    if (flen < 4u || (UINT32)flen > len - off) {
      break;
    }
    if (!sm_next_struct(table, len, off, &next) || next <= off) {
      break;
    }
    str_off = off + flen;
    if (type == 0u) {
      if (flen >= 0x09u) {
        sm_field(out->bios_vendor, sizeof(out->bios_vendor), table, len,
                 str_off, table[off + 4u]);
        sm_field(out->bios_version, sizeof(out->bios_version), table, len,
                 str_off, table[off + 5u]);
        sm_field(out->bios_date, sizeof(out->bios_date), table, len,
                 str_off, table[off + 8u]);
        out->has_bios = 1u;
      }
    } else if (type == 1u) {
      if (flen >= 0x08u) {
        sm_field(out->system_vendor, sizeof(out->system_vendor), table, len,
                 str_off, table[off + 4u]);
        sm_field(out->system_product, sizeof(out->system_product), table, len,
                 str_off, table[off + 5u]);
        sm_field(out->system_version, sizeof(out->system_version), table, len,
                 str_off, table[off + 6u]);
        sm_field(out->system_serial, sizeof(out->system_serial), table, len,
                 str_off, table[off + 7u]);
        out->has_system = 1u;
      }
    } else if (type == 2u) {
      if (flen >= 0x08u) {
        sm_field(out->board_vendor, sizeof(out->board_vendor), table, len,
                 str_off, table[off + 4u]);
        sm_field(out->board_product, sizeof(out->board_product), table, len,
                 str_off, table[off + 5u]);
        sm_field(out->board_version, sizeof(out->board_version), table, len,
                 str_off, table[off + 6u]);
        sm_field(out->board_serial, sizeof(out->board_serial), table, len,
                 str_off, table[off + 7u]);
        out->has_board = 1u;
      }
    } else if (type == 17u) {
      UINT32 size_mb = 0u;
      UINT16 speed = 0u;
      UINT8  mtype = 0u;

      if (out->mem_slots < 255u) {
        out->mem_slots++;
      }
      if (flen >= 0x13u) {
        UINT16 raw_size = sm_le16(table + off + 0x0Cu);

        mtype = table[off + 0x12u];
        if (raw_size == 0xFFFFu) {
          if (flen >= 0x20u) {
            size_mb = sm_le32(table + off + 0x1Cu) & 0x7FFFFFFFu;
          }
        } else if (raw_size != 0u) {
          size_mb = raw_size;
        }
        if (flen >= 0x17u) {
          speed = sm_le16(table + off + 0x15u);
        }
        if (speed == 0u && flen >= 0x22u) {
          speed = sm_le16(table + off + 0x20u);
        }
      }
      if (size_mb != 0u) {
        if (out->mem_modules < 255u) {
          out->mem_modules++;
        }
        if (!out->has_memory) {
          out->mem_size_mb = size_mb;
          out->mem_type = mtype;
          out->mem_speed_mts = speed;
          if (flen >= 0x1Bu) {
            sm_field(out->mem_vendor, sizeof(out->mem_vendor), table, len,
                     str_off, table[off + 0x17u]);
            sm_field(out->mem_part, sizeof(out->mem_part), table, len,
                     str_off, table[off + 0x1Au]);
          } else {
            out->mem_vendor[0] = '\0';
            out->mem_part[0] = '\0';
          }
          out->has_memory = 1u;
        }
      }
    }
    count++;
    if (type == 127u) {
      break;
    }
    off = next;
  }
  return count;
}
