/**
 * Novus OS - NTFS directories, records and formatting.
 *
 * Directory indexes are kept resident in the INDEX_ROOT attribute on the
 * write side: that is enough for the standard Novus tree (a few dozen names
 * per directory) and avoids the INDX allocation path when inserting. Reading
 * a foreign NTFS volume whose names live in INDX records is supported - the
 * walk follows $INDEX_ROOT's record size and $BITMAP, one record at a time.
 */

#include "kernel.h"
#include "heap.h"
#include "novus/block.h"
#include "ntfs.h"
#include "ntfs_int.h"

#define NTF_IDX_ROOT_SPACE (NTFS_RECORD_SIZE - 0x80u)

static UINT32 ntf_utf8_next(const char *s, UINT32 *cp);

/* NTFS compares names after mapping every code unit through $UpCase, so
 * "README.TXT" and "readme.txt" are one name. A zero entry - or a volume
 * with no readable table - falls back to the formatter's own fold. */
static UINT32 ntf_fold(ntfs_fs_t *fs, UINT32 cp) {
  if (cp < (UINT32)NTF_UPCASE_ENTRIES && fs != NULL && fs->upcase != NULL) {
    UINT32 u = (UINT32)fs->upcase[cp];
    if (u != 0u) {
      return u;
    }
  }
  return ntf_upcase_fallback(cp);
}

/* Compare two UTF-8 names the way an NTFS index does. Returns <0, 0, >0. */
static int ntf_name_cmp(ntfs_fs_t *fs, const char *a, const char *b) {
  UINT32 ia = 0u;
  UINT32 ib = 0u;

  if (a == NULL || b == NULL) {
    return (a == b) ? 0 : (a == NULL ? -1 : 1);
  }
  for (;;) {
    UINT32 ca = 0u;
    UINT32 cb = 0u;
    UINT32 na;
    UINT32 nb;
    UINT32 fa;
    UINT32 fb;

    na = (a[ia] != '\0') ? ntf_utf8_next(a + ia, &ca) : 0u;
    nb = (b[ib] != '\0') ? ntf_utf8_next(b + ib, &cb) : 0u;
    if (na == 0u && a[ia] != '\0') { /* malformed: compare the raw byte */
      ca = (UINT8)a[ia];
      na = 1u;
    }
    if (nb == 0u && b[ib] != '\0') {
      cb = (UINT8)b[ib];
      nb = 1u;
    }
    if (na == 0u && nb == 0u) {
      return 0;
    }
    if (na == 0u) {
      return -1;
    }
    if (nb == 0u) {
      return 1;
    }
    fa = ntf_fold(fs, ca);
    fb = ntf_fold(fs, cb);
    ia += na;
    ib += nb;
    if (fa != fb) {
      return fa < fb ? -1 : 1;
    }
  }
}

/* Decode one UTF-8 sequence. Returns the number of bytes consumed (0 on a
 * malformed sequence, in which case one byte is skipped by the caller). */
static UINT32 ntf_utf8_next(const char *s, UINT32 *cp) {
  const UINT8 *p = (const UINT8 *)s;
  UINT32 need;
  UINT32 c;
  UINT32 i;

  if (p[0] < 0x80u) {
    *cp = p[0];
    return 1u;
  }
  if ((p[0] & 0xE0u) == 0xC0u) {
    c = p[0] & 0x1Fu;
    need = 1u;
  } else if ((p[0] & 0xF0u) == 0xE0u) {
    c = p[0] & 0x0Fu;
    need = 2u;
  } else if ((p[0] & 0xF8u) == 0xF0u) {
    c = p[0] & 0x07u;
    need = 3u;
  } else {
    return 0u;
  }
  for (i = 1u; i <= need; i++) {
    if ((p[i] & 0xC0u) != 0x80u) {
      return 0u;
    }
    c = (c << 6) | (p[i] & 0x3Fu);
  }
  *cp = c;
  return need + 1u;
}

/* NTFS stores names as UTF-16LE. Names that do not fit Latin-1 used to be
 * flattened to '?' here, which made every CJK name on a foreign volume
 * unopenable: the lookup then compared against "???" and never matched.
 * Encode to UTF-8 instead, truncating on a character boundary. */
static UINT32 ntf_u16_to_utf8(UINT16 c, char *out) {
  if (c < 0x80u) {
    out[0] = (char)c;
    return 1u;
  }
  if (c < 0x800u) {
    out[0] = (char)(0xC0u | (c >> 6));
    out[1] = (char)(0x80u | (c & 0x3Fu));
    return 2u;
  }
  out[0] = (char)(0xE0u | (c >> 12));
  out[1] = (char)(0x80u | ((c >> 6) & 0x3Fu));
  out[2] = (char)(0x80u | (c & 0x3Fu));
  return 3u;
}

static UINT32 ntf_cp_to_utf8(UINT32 c, char *out) {
  if (c < 0x80u) {
    out[0] = (char)c;
    return 1u;
  }
  if (c < 0x800u) {
    out[0] = (char)(0xC0u | (c >> 6));
    out[1] = (char)(0x80u | (c & 0x3Fu));
    return 2u;
  }
  if (c < 0x10000u) {
    return ntf_u16_to_utf8((UINT16)c, out);
  }
  if (c > 0x10FFFFu) {
    c = 0xFFFDu;
  }
  out[0] = (char)(0xF0u | (c >> 18));
  out[1] = (char)(0x80u | ((c >> 12) & 0x3Fu));
  out[2] = (char)(0x80u | ((c >> 6) & 0x3Fu));
  out[3] = (char)(0x80u | (c & 0x3Fu));
  return 4u;
}

void ntf_name_to_u16(const char *name, UINT8 *out, UINT32 *len_out,
                     UINT32 cap) {
  UINT32 at = 0u;
  UINT32 n = 0u;

  while (name[at] != '\0') {
    UINT32 cp = 0u;
    UINT32 used = ntf_utf8_next(name + at, &cp);
    UINT32 units;
    UINT16 u[2];

    if (used == 0u) {
      at++;
      continue;
    }
    if (cp > 0x10FFFFu) {
      cp = 0xFFFDu;
    }
    if (cp >= 0x10000u) {
      UINT32 v = cp - 0x10000u;

      u[0] = (UINT16)(0xD800u | (v >> 10));
      u[1] = (UINT16)(0xDC00u | (v & 0x3FFu));
      units = 2u;
    } else {
      u[0] = (UINT16)cp;
      units = 1u;
    }
    if ((n + units) * 2u > cap) {
      break;
    }
    out[n * 2u] = (UINT8)(u[0] & 0xFFu);
    out[n * 2u + 1u] = (UINT8)(u[0] >> 8);
    if (units == 2u) {
      out[(n + 1u) * 2u] = (UINT8)(u[1] & 0xFFu);
      out[(n + 1u) * 2u + 1u] = (UINT8)(u[1] >> 8);
    }
    n += units;
    at += used;
  }
  *len_out = n;
}

/* Units a name occupies in UTF-16, saturating one past the NTFS limit. Every
 * field that describes a stored name counts code units, not UTF-8 bytes: the
 * index entry's key length, the FILE_NAME key's own length and the "is this
 * name too long" check all have to agree on this number. Counting bytes made
 * every non-ASCII name produce an entry whose key length ran past the name it
 * held ("中文.txt" is 10 bytes but 6 units, so 8 bytes of zero padding were
 * declared as part of the key), which Windows reads as a damaged index. */
static UINT32 ntf_name_units(const char *name) {
  UINT32 at = 0u;
  UINT32 n = 0u;

  if (name == NULL) {
    return 0u;
  }
  while (name[at] != '\0') {
    UINT32 cp = 0u;
    UINT32 used = ntf_utf8_next(name + at, &cp);

    if (used == 0u) {
      at++;
      continue;
    }
    n += (cp >= 0x10000u) ? 2u : 1u;
    if (n > NTFS_NAME_MAX) {
      return n;
    }
    at += used;
  }
  return n;
}

/* A name that does not fit used to be stored truncated: create reported
 * success, the entry and the FILE_NAME attribute both held a different name,
 * lookup of what the caller asked for failed, and a second over-long name
 * could fold onto the first one. Refuse the operation instead. */
static int ntf_name_fits(const char *name) {
  if (name == NULL || name[0] == '\0' || ntf_name_units(name) > NTFS_NAME_MAX) {
    kputs("[NTFS] name is empty or longer than 255 characters\n");
    return 0;
  }
  return 1;
}

static void ntf_name_from_u16(const UINT8 *src, UINT32 len, char *out,
                              UINT32 cap) {
  UINT32 i;
  UINT32 pos = 0u;

  if (cap == 0u) {
    return;
  }
  out[0] = '\0';
  for (i = 0u; i < len; i++) {
    UINT16 c = ntf_le16(src + i * 2u);
    UINT32 cp = c;
    char   tmp[4];
    UINT32 n;

    if (c >= 0xD800u && c <= 0xDBFFu && i + 1u < len) {
      UINT16 lo = ntf_le16(src + (i + 1u) * 2u);

      if (lo >= 0xDC00u && lo <= 0xDFFFu) {
        cp = 0x10000u + (((UINT32)(c - 0xD800u)) << 10) +
             (UINT32)(lo - 0xDC00u);
        i++;
      }
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
      cp = 0xFFFDu; /* lone surrogate: not representable */
    }
    n = ntf_cp_to_utf8(cp, tmp);
    if (pos + n + 1u > cap) {
      break; /* keep the name valid UTF-8 rather than split a character */
    }
    memcpy(out + pos, tmp, n);
    pos += n;
  }
  out[pos] = '\0';
}

static UINT32 ntf_align8(UINT32 v) { return (v + 7u) & ~7u; }

/* INDX records carry the same update-sequence fixup as MFT records, but at
 * offset 0x28 and with an index header at 0x18.
 *
 * Returns 0 when every sector ended in the recorded sequence number and -1
 * when one did not. The old version returned silently on a mismatch, so a
 * block torn by a power cut was then parsed with each sector's last two
 * bytes still replaced by the sequence number: one garbage name, no error. */
static int ntf_indx_fixup(UINT8 *b, UINT32 size, int encode) {
  UINT16 uo = ntf_le16(b + 4);
  UINT16 uc = ntf_le16(b + 6);
  UINT16 usn;
  UINT32 i;

  if (uo == 0u || uc < 2u || (UINT32)uo + 2u * uc > size) {
    return -1;
  }
  usn = encode ? (UINT16)(ntf_le16(b + uo) + 1u) : ntf_le16(b + uo);
  if (encode) {
    ntf_st16(b + uo, usn);
  }
  for (i = 1u; i < uc; i++) {
    UINT32 at = i * NTFS_SECTOR_SIZE;
    if (at > size) {
      return -1;
    }
    if (encode) {
      ntf_st16(b + uo + 2u * i, ntf_le16(b + at - 2u));
      ntf_st16(b + at - 2u, usn);
    } else {
      /* The sector's last two bytes hold the sequence number; the bytes it
       * displaced are the array entry. Comparing the array entry (as this
       * did) never matches, and restoring the number instead of the saved
       * bytes left the block permanently modified. */
      if (ntf_le16(b + at - 2u) != usn) {
        return -1;
      }
      ntf_st16(b + at - 2u, ntf_le16(b + uo + 2u * i));
    }
  }
  return 0;
}

/* Size of one index record for this directory. $INDEX_ROOT carries it at
 * offset 8; the boot sector's "clusters per index record" is only the
 * volume default, and the two differ on a volume with 64 KiB clusters (one
 * cluster holds sixteen 4 KiB index records). A value that cannot be a
 * record - not a whole number of sectors, below one MFT record, or larger
 * than anything this driver allocates - falls back to the volume default. */
static UINT32 ntf_index_block_size(const UINT8 *v, UINT32 vlen, UINT32 def) {
  UINT32 s;

  if (v == NULL || vlen < 0x10u) {
    return def;
  }
  s = ntf_le32(v + 8);
  if (s >= NTFS_RECORD_SIZE && s <= 65536u && (s % NTFS_SECTOR_SIZE) == 0u) {
    return s;
  }
  return def;
}

/* How many index records $INDEX_ALLOCATION describes, or 0 when the
 * directory keeps its entries in the resident root. This counts records,
 * not clusters: on a 64 KiB-cluster volume one cluster holds sixteen 4 KiB
 * records, and counting clusters made the write path believe a sixteen
 * record directory was a single-block one and rewrite only the first. */
static UINT32 ntf_indx_records(ntfs_fs_t *fs, UINT32 dir, UINT32 rsize) {
  ntfs_attr_t at;
  UINT64      bytes;
  UINT32      n;

  if (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &at) != 0 ||
      !at.non_resident || at.n_runs == 0u) {
    kfree(at.value);
    return 0u;
  }
  bytes = at.data_size;
  if (at.alloc_size != 0u && at.alloc_size < bytes) {
    bytes = at.alloc_size;
  }
  kfree(at.value);
  if (rsize == 0u) {
    return 0u;
  }
  n = (UINT32)(bytes / rsize);
  return (n > 0x10000u) ? 0x10000u : n;
}

/* Read index record `vcn` into `buf` (rsize bytes). Returns 0 on success and
 * -1 when the record cannot be read, does not start with the INDX signature,
 * or its update sequence does not match (a torn write). */
static int ntf_indx_record_read(ntfs_fs_t *fs, const ntfs_attr_t *at,
                                UINT32 rsize, UINT32 vcn, UINT8 *buf) {
  if (ntf_run_read(fs, at->runs, at->n_runs, (UINT64)vcn * rsize, buf,
                   rsize) != 0) {
    return -1;
  }
  if (memcmp(buf, "INDX", 4) != 0) {
    return -1;
  }
  if (ntf_indx_fixup(buf, rsize, 0) != 0) {
    return -1;
  }
  return 0;
}

/* Write index record `vcn` back. Unlike the old version this writes exactly
 * one record: when a cluster holds several records, writing the whole cluster
 * put back the other records as they were read, undoing any fixup the
 * volume had in place for them. The record is addressed by its own offset in
 * $INDEX_ALLOCATION: a directory whose index spans several records only ever
 * got record 0 rewritten before, so every write into one of the others landed
 * on the wrong record. */
static int ntf_indx_write(ntfs_fs_t *fs, UINT32 dir, UINT32 vcn, UINT8 *buf,
                          UINT32 rsize) {
  ntfs_attr_t at;
  int         rc;

  if (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &at) != 0 ||
      !at.non_resident || at.n_runs == 0u) {
    kfree(at.value);
    return -1;
  }
  if (ntf_indx_fixup(buf, rsize, 1) != 0) {
    kfree(at.value);
    return -1;
  }
  rc = ntf_run_write(fs, at.runs, at.n_runs, (UINT64)vcn * rsize, buf, rsize);
  kfree(at.value);
  return rc;
}

/* Build an empty INDX record of `rsize` bytes in `buf`. */
static void ntf_indx_init(UINT8 *buf, UINT32 rsize, UINT32 vcn) {
  memset(buf, 0, rsize);
  memcpy(buf, "INDX", 4);
  ntf_st16(buf + 4, 0x28u);
  ntf_st16(buf + 6, (UINT16)(rsize / NTFS_SECTOR_SIZE + 1u));
  ntf_st64(buf + 0x10, vcn);
  /* Entries start after the update-sequence array: 0x18 + 0x28 = 0x40. */
  ntf_st32(buf + 0x18, 0x28u);
  ntf_st32(buf + 0x1C, 0x38u);
  ntf_st32(buf + 0x20, rsize - 0x18u);
  buf[0x24] = 0u;
  ntf_st16(buf + 0x40 + 8u, 0x10u);
  ntf_st16(buf + 0x40 + 12u, NTFS_IDX_LAST);
}

static void ntf_memmove(void *dst, const void *src, UINT32 n) {
  UINT8       *d = (UINT8 *)dst;
  const UINT8 *s = (const UINT8 *)src;
  UINT32       i;

  if (d == s || n == 0u) {
    return;
  }
  if (d < s) {
    for (i = 0u; i < n; i++) {
      d[i] = s[i];
    }
  } else {
    for (i = n; i != 0u; i--) {
      d[i - 1u] = s[i - 1u];
    }
  }
}

/* ---- index ---------------------------------------------------------- */

static const UINT8 *ntf_index_root_value(const UINT8 *rec, UINT32 *vlen) {
  const UINT8 *a = NULL;
  UINT32 off = ntf_rec_attr_off(rec);
  UINT32 used = ntf_le32(rec + 0x18);

  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(rec + off);
    UINT32 len = ntf_le32(rec + off + 4);
    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_INDEX_ROOT && rec[off + 9] == 0u) {
      a = rec + off;
      break;
    }
    off += len;
  }
  if (a == NULL) {
    return NULL;
  }
  *vlen = ntf_le32(a + 0x10);
  return a + ntf_le16(a + 0x14);
}

/* One damaged entry spoils the whole listing. Stopping at it handed back the
 * names in front of it with a success code, and skipping it hid that one name
 * from `ls` and made `lookup` answer "no such file" - both read exactly like a
 * healthy directory. */
static int ntf_index_damage(const char *why) {
  static UINT32 reported;

  if (reported < 8u) {
    reported++;
    kputs("[NTFS] damaged index entry (");
    kputs(why);
    kputs("); listing refused\n");
  }
  return -1;
}

/* The same, for a rebuild: a write that cannot trust the entries it is about
 * to copy is refused, because the alternative it used to take - rebuilding
 * from the entries in front of the damage - deleted the rest of the
 * directory and returned success. */
static int ntf_index_write_refuse(const char *why) {
  static UINT32 reported;

  if (reported < 8u) {
    reported++;
    kputs("[NTFS] damaged index entry (");
    kputs(why);
    kputs("); write refused\n");
  }
  return -1;
}

/* Geometry that both a listing and a rebuild may trust. The read path and the
 * two write paths each carried their own idea of "well formed", and the write
 * ones treated a zero entry length as the end of the list: one torn entry made
 * a create rewrite the block with a list that ended there, permanently
 * deleting every name behind it, and report success. Returns NULL when the
 * whole list is well formed, otherwise the reason. */
static const char *ntf_index_geom(const UINT8 *v, UINT32 base, UINT32 total,
                                  UINT32 limit) {
  UINT32 at = base;
  UINT32 end;

  if (base < 0x10u || base + 0x10u > limit || total < 0x10u) {
    return "entries out of range";
  }
  /* `total` is documented as the length of the entries themselves, but both
   * our own writer and some real volumes count it from the start of the value
   * instead. The bytes that actually exist are the hard bound; `total` only
   * says where a writer believes the entries stop. */
  end = (total > limit - base) ? limit : base + total;
  for (;;) {
    const UINT8 *e;
    UINT32       elen;
    UINT32       keylen;

    if (at + 0x10u > end) {
      return "no end marker";
    }
    e = v + at;
    elen = ntf_le16(e + 8);
    keylen = ntf_le16(e + 10);
    if (elen < 0x10u) {
      return "length 0";
    }
    if ((elen & 7u) != 0u) {
      return "unaligned length";
    }
    if (elen > end - at) {
      return "overruns the record";
    }
    if ((ntf_le16(e + 12) & NTFS_IDX_LAST) != 0u) {
      return NULL;
    }
    /* A FILE_NAME key is a 0x42-byte fixed part followed by the name in
     * UTF-16. A key that does not cover both, a zero name length, or a key
     * that does not fit inside its own entry is not a name we can read:
     * reading one of those decoded bytes of the next entry as a name. */
    if (keylen < 0x42u || e[0x10u + 0x40u] == 0u ||
        0x42u + (UINT32)e[0x10u + 0x40u] * 2u > keylen ||
        0x10u + keylen > elen) {
      return "name length";
    }
    at += elen;
  }
}

static int ntf_index_scan(const UINT8 *v, UINT32 base, UINT32 total,
                          UINT32 limit, ntf_index_cb_t cb, void *arg) {
  const char *why = ntf_index_geom(v, base, total, limit);
  UINT32      at = base;
  UINT32      end;

  if (why != NULL) {
    return ntf_index_damage(why);
  }
  end = (total > limit - base) ? limit : base + total;
  while (at + 0x10u <= end) {
    const UINT8 *e = v + at;
    UINT32 elen = ntf_le16(e + 8);
    UINT16 flags = ntf_le16(e + 12);
    UINT64 ref = ntf_le64(e);
    UINT32 recno = ntf_record_from_ref(ref);
    const UINT8 *key = e + 0x10;
    char    name[NTFS_NAME_UTF8_MAX];
    UINT32  nl;
    UINT8   is_dir;
    UINT64  size;

    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    nl = key[0x40];
    ntf_name_from_u16(key + 0x42, nl, name, sizeof(name));
    is_dir = ((ntf_le32(key + 0x38) & 0x10u) != 0u) ? 1u : 0u;
    size = ntf_le64(key + 0x30);
    if (cb(arg, recno, name, is_dir, size) != 0) {
      return 1;
    }
    at += elen;
  }
  return 0;
}

/* 1 when $BITMAP marks index record `vcn` in use, 0 when it is free, -1 when
 * the bitmap cannot be read. NTFS keeps the bit set for exactly the records
 * that hold entries, so a preallocated tail of zeroed records is skipped
 * instead of being mistaken for damage. */
static int ntf_indx_bit(ntfs_fs_t *fs, const ntfs_attr_t *bm, UINT32 vcn) {
  UINT64 off = (UINT64)(vcn / 8u);
  UINT8  b;

  if (bm->non_resident) {
    if (off >= bm->data_size) {
      /* A bitmap that stops before the records it describes cannot say
       * whether they are in use. Answering "free" dropped every name in
       * them and still reported a complete listing. */
      return -1;
    }
    if (ntf_run_read(fs, bm->runs, bm->n_runs, off, &b, 1u) != 0) {
      return -1;
    }
  } else {
    if (off >= bm->value_len) {
      return -1;
    }
    b = bm->value[off];
  }
  return (int)((b >> (vcn % 8u)) & 1u);
}

/* Counts the name-bearing entries of an index, for the "is the tree really
 * empty" check below. */
static int ntf_count_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                        UINT64 size) {
  (void)rec;
  (void)name;
  (void)is_dir;
  (void)size;
  if (arg != NULL) {
    (*(UINT32 *)arg)++;
  }
  return 0;
}

/* Counts names on the way to the caller's callback. "The tree was read and
 * holds names" and "the tree was read and holds nothing" are different
 * answers: the second one has to be checked against the root before it is
 * reported as an empty directory. */
typedef struct {
  ntf_index_cb_t cb;
  void          *arg;
  UINT32         names;
} ntf_pump_t;

static int ntf_pump_name(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                         UINT64 size) {
  ntf_pump_t *p = (ntf_pump_t *)arg;

  p->names++;
  return p->cb(p->arg, rec, name, is_dir, size);
}

int ntf_index_walk(ntfs_fs_t *fs, UINT32 dir, ntf_index_cb_t cb, void *arg) {
  UINT8        rec[NTFS_RECORD_SIZE];
  UINT32       vlen = 0u;
  const UINT8 *v;
  ntfs_attr_t  at;
  ntfs_attr_t  bm;
  UINT8       *blk;
  UINT32       rsize;
  UINT32       nrec;
  UINT32       vcn;
  UINT32       entries_off;
  UINT32       total;
  ntf_pump_t   pump;
  int          have_bm = 0;
  int          bad = 0;
  int          stop = 0;

  if (cb == NULL || ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  pump.cb = cb;
  pump.arg = arg;
  pump.names = 0u;
  v = ntf_index_root_value(rec, &vlen);
  if (v == NULL || vlen < 0x30u) {
    return -1;
  }
  rsize = ntf_index_block_size(v, vlen, fs->index_record_size);
  /* A directory larger than INDEX_ROOT can hold is an index *tree*: entries
   * live in INDX records reached through $INDEX_ALLOCATION, and the root
   * only keeps the separators. Walking it is per record, not per cluster:
   * one cluster holds sixteen 4 KiB records on a 64 KiB-cluster volume, and
   * an 8 KiB record spans eight 1 KiB clusters. Stepping by cluster read one
   * record per cluster and scanned past the rest of the directory. */
  if (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &at) == 0 &&
      at.non_resident && at.n_runs != 0u) {
    nrec = ntf_indx_records(fs, dir, rsize);
    blk = (UINT8 *)kmalloc(rsize);
    if (blk == NULL) {
      bad = 1;
    }
    if (ntfs_attr_load(fs, dir, NTFS_AT_BITMAP, &bm) == 0) {
      have_bm = 1;
    }
    for (vcn = 0u; !bad && !stop && vcn < nrec; vcn++) {
      const UINT8 *h;
      int          used = 1;
      int          rc;

      if (have_bm) {
        used = ntf_indx_bit(fs, &bm, vcn);
        if (used < 0) {
          bad = 1; /* the bitmap itself is unreadable: cannot tell */
          break;
        }
      }
      if (used == 0) {
        continue;
      }
      rc = ntf_indx_record_read(fs, &at, rsize, vcn, blk);
      if (rc != 0) {
        /* An allocated record that cannot be read - or whose update
         * sequence does not match, i.e. a torn write - must fail the walk.
         * Skipping it returned a directory listing that silently lacked
         * every name in that record. */
        bad = 1;
        break;
      }
      h = blk + 0x18;
      entries_off = ntf_le32(h);
      total = ntf_le32(h + 4);
      /* The entries live past the index header, so an offset inside it (or
       * past the record) would be scanned as if it held entries: the header
       * bytes decode into a truncated entry and the listing comes back empty
       * or short with a success code. */
      if (entries_off < 0x10u || entries_off > rsize - 0x18u ||
          total < 0x10u || total > rsize - 0x18u) {
        bad = 1;
        break;
      }
      rc = ntf_index_scan(h, entries_off, total, rsize - 0x18u,
                          ntf_pump_name, &pump);
      if (rc < 0) {
        bad = 1;
        break;
      }
      if (rc != 0) {
        stop = 1;
      }
    }
    kfree(blk);
    if (have_bm) {
      kfree(bm.value);
    }
    kfree(at.value);
    if (bad) {
      kputs("[NTFS] index record or $BITMAP unreadable; listing refused\n");
      return -1;
    }
    if (pump.names != 0u) {
      return 0;
    }
    /* No record handed back a single name, so the tree either really is
     * empty or it is damaged in a way that reads exactly like empty. The root
     * keeps the last name of each child record as a separator: while it still
     * keeps one, the records it points at lost their entries, and answering
     * "empty directory" hides that - `ls` printed nothing while every name
     * was still on disk. A tree whose children were all removed has no
     * separators left, which is the legal shape this must not reject. */
    {
      UINT32 sep = 0u;

      entries_off = ntf_le32(v + 0x10);
      total = ntf_le32(v + 0x14);
      /* A root whose entries start inside its own header, or end past the
       * value, cannot be counted. Counting it as "no separators" would answer
       * an empty directory. */
      if (entries_off < 0x10u || 0x10u + entries_off > vlen || total > vlen) {
        return ntf_index_damage("index root entries out of range");
      }
      if (ntf_index_scan(v, 0x10u + entries_off, total, vlen,
                         ntf_count_cb, &sep) < 0) {
        return -1;
      }
      if (sep != 0u) {
        kputs("[NTFS] index tree listed no names but the root keeps ");
        kputs_hex(sep);
        kputs(" separator(s); listing refused\n");
        return -1;
      }
    }
    return 0;
  }
  entries_off = ntf_le32(v + 0x10);
  total = ntf_le32(v + 0x14);
  /* A directory small enough to keep its whole index in $INDEX_ROOT used to
   * be read with the scan's answer thrown away, so a damaged entry there was
   * a successful, short listing. */
  if (entries_off < 0x10u || 0x10u + entries_off > vlen ||
      total < 0x10u || total > vlen) {
    return ntf_index_damage("index root entries out of range");
  }
  if (ntf_index_scan(v, 0x10u + entries_off, total, vlen, cb, arg) < 0) {
    return -1;
  }
  return 0;
}

typedef struct {
  ntfs_fs_t  *fs;
  const char *want;
  UINT32      found;
} ntf_find_ctx_t;

static int ntf_find_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                       UINT64 size) {
  ntf_find_ctx_t *c = (ntf_find_ctx_t *)arg;
  (void)is_dir;
  (void)size;
  if (ntf_name_cmp(c->fs, c->want, name) == 0) {
    c->found = rec;
    return 1;
  }
  return 0;
}

/* Same as ntfs_lookup, but tells "not there" (0, *rec_out = 0) apart from
 * "the index could not be read" (-1). The create paths use this one: a walk
 * that failed made ntfs_lookup answer "not found", and creating the name
 * then appended a second entry for a file that was there all along. */
static int ntf_lookup_rec(ntfs_fs_t *fs, UINT32 dir, const char *name,
                          UINT32 *rec_out) {
  ntf_find_ctx_t c;

  if (rec_out != NULL) {
    *rec_out = 0u;
  }
  if (name == NULL || name[0] == '\0') {
    return 0;
  }
  if (name[0] == '.' && name[1] == '\0') {
    if (rec_out != NULL) {
      *rec_out = dir;
    }
    return 0;
  }
  if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
    UINT8 rec[NTFS_RECORD_SIZE];
    UINT32 off;
    UINT32 used;

    if (ntfs_record_read(fs, dir, rec) != 0) {
      return -1;
    }
    /* The FILE_NAME attribute of the directory names its parent. */
    off = ntf_rec_attr_off(rec);
    used = ntf_le32(rec + 0x18);
    while (off + NTFS_ATTR_HDR <= used) {
      UINT32 t = ntf_le32(rec + off);
      UINT32 len = ntf_le32(rec + off + 4);
      if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
        break;
      }
      if (t == NTFS_AT_FILE_NAME && rec[off + 9] == 0u) {
        const UINT8 *v = rec + off + ntf_le16(rec + off + 0x14);
        if (rec_out != NULL) {
          *rec_out = (UINT32)ntf_le64(v) & 0xFFFFFFFFu;
        }
        return 0;
      }
      off += len;
    }
    return 0;
  }
  c.fs = fs;
  c.want = name;
  c.found = 0u;
  if (ntf_index_walk(fs, dir, ntf_find_cb, &c) != 0) {
    return -1;
  }
  if (rec_out != NULL) {
    *rec_out = c.found;
  }
  return 0;
}

UINT32 ntfs_lookup(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 rec = 0u;

  (void)ntf_lookup_rec(fs, dir, name, &rec);
  return rec;
}

typedef struct {
  void (*cb)(void *arg, UINT32 ino, const char *name);
  void *arg;
} ntf_ls_ctx_t;

static int ntf_list_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                       UINT64 size) {
  ntf_ls_ctx_t *c = (ntf_ls_ctx_t *)arg;
  (void)is_dir;
  (void)size;
  c->cb(c->arg, rec, name);
  return 0;
}

int ntfs_readdir(ntfs_fs_t *fs, UINT32 dir,
                 void (*cb)(void *arg, UINT32 ino, const char *name),
                 void *arg) {
  ntf_ls_ctx_t c;

  if (cb == NULL) {
    return -1;
  }
  c.cb = cb;
  c.arg = arg;
  return ntf_index_walk(fs, dir, ntf_list_cb, &c);
}

/* ---- record construction --------------------------------------------- */

static UINT32 ntf_put_attr_resident_cap(UINT8 *rec, UINT32 off, UINT32 type,
                                        UINT16 id, const UINT8 *value,
                                        UINT32 vlen, UINT32 cap) {
  UINT8 *a = rec + off;
  UINT32 total = ntf_align8(NTFS_ATTR_HDR + (cap > vlen ? cap : vlen));

  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  a[8] = 0u;
  a[9] = 0u;
  ntf_st16(a + 0x0A, 0u);
  ntf_st16(a + 0x0C, 0u);
  ntf_st16(a + 0x0E, id);
  ntf_st32(a + 0x10, vlen);
  ntf_st16(a + 0x14, NTFS_ATTR_HDR);
  ntf_st16(a + 0x16, 0u);
  if (vlen != 0u && value != NULL) {
    memcpy(a + NTFS_ATTR_HDR, value, vlen);
  }
  return total;
}

static UINT32 ntf_put_attr_resident(UINT8 *rec, UINT32 off, UINT32 type,
                                    UINT16 id, const UINT8 *value,
                                    UINT32 vlen) {
  return ntf_put_attr_resident_cap(rec, off, type, id, value, vlen, vlen);
}

/* Room for one attribute of `total` bytes plus the 8-byte end marker. The
 * builders below used to write attributes and a fixed 700-byte DATA
 * reservation without asking whether the 1024-byte record could hold them:
 * a long FILE_NAME (up to 576 bytes of value) plus that reservation wrote
 * hundreds of bytes past the stack `rec[NTFS_RECORD_SIZE]`. */
static int ntf_attr_room(UINT32 off, UINT32 total) {
  if (off > NTFS_RECORD_SIZE || total > NTFS_RECORD_SIZE - off) return 0;
  return NTFS_RECORD_SIZE - off - total >= 8u;
}

static UINT32 ntf_put_attr_nonres(UINT8 *rec, UINT32 off, UINT32 type,
                                  UINT16 id, UINT64 lcn, UINT64 clusters,
                                  UINT64 data_size, UINT64 alloc_size) {
  UINT8 *a = rec + off;
  UINT32 lb = 1u;
  UINT32 ob = 1u;
  UINT32 at;
  UINT32 total;

  while (lb < 8u && (clusters >> (8u * lb)) != 0u) {
    lb++;
  }
  while (ob < 8u && (lcn >> (8u * ob)) != 0u) {
    ob++;
  }
  total = ntf_align8(0x40u + 1u + lb + ob + 1u);
  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  a[8] = 1u;
  ntf_st16(a + 0x0E, id);
  ntf_st64(a + 0x10, 0u);            /* start VCN */
  ntf_st64(a + 0x18, clusters - 1u); /* last VCN */
  ntf_st16(a + 0x20, 0x40u);         /* runlist offset */
  ntf_st16(a + 0x22, 0u);
  ntf_st64(a + 0x28, alloc_size);
  ntf_st64(a + 0x30, data_size);
  ntf_st64(a + 0x38, data_size);
  /* One run: length then signed LCN delta, at the declared 0x40 offset. */
  a[0x40] = (UINT8)((lb & 0x0Fu) | ((ob & 0x0Fu) << 4));
  at = 0x41u;
  {
    UINT32 i;
    for (i = 0u; i < lb; i++) {
      a[at++] = (UINT8)((clusters >> (8u * i)) & 0xFFu);
    }
    for (i = 0u; i < ob; i++) {
      a[at++] = (UINT8)((lcn >> (8u * i)) & 0xFFu);
    }
  }
  a[at] = 0u;
  return total;
}

static UINT32 ntf_filename_value(UINT8 *v, UINT32 parent, const char *name,
                                 UINT8 is_dir, UINT64 size, UINT8 ns) {
  UINT32 n = 0u;
  UINT32 vlen;

  ntf_st64(v, (UINT64)parent);
  ntf_st64(v + 0x28, size);
  ntf_st64(v + 0x30, size);
  ntf_st32(v + 0x38, is_dir ? 0x10u : 0x20u);
  v[0x41] = ns;
  ntf_name_to_u16(name, v + 0x42, &n, NTFS_NAME_MAX * 2u);
  v[0x40] = (UINT8)n;
  vlen = 0x42u + n * 2u;
  return vlen;
}

int ntf_record_build(ntfs_fs_t *fs, UINT32 recno, UINT16 flags,
                     const char *name, UINT32 parent, UINT8 is_dir,
                     const UINT8 *data, UINT32 data_len) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT8  v[NTFS_RECORD_SIZE];
  UINT32 off = 0x38u;
  UINT16 id = 1u;
  UINT32 vlen;
  UINT64 size = is_dir ? 0u : data_len;

  (void)fs;
  memset(rec, 0, sizeof(rec));
  memcpy(rec, "FILE", 4);
  ntf_st16(rec + 4, NTFS_USA_OFF);
  ntf_st16(rec + 6, 3u);
  ntf_st16(rec + 0x10, 1u);
  ntf_st16(rec + 0x12, 1u);
  ntf_st16(rec + 0x14, 0x38u);
  ntf_st16(rec + 0x16, flags);
  ntf_st32(rec + 0x1C, NTFS_RECORD_SIZE);
  ntf_st16(rec + 0x28, 4u);
  ntf_st32(rec + 0x2C, recno);

  /* STANDARD_INFORMATION. The value is four FILETIMEs followed by the
   * attribute flags at 0x20; the flags used to be written at 0x00, which put
   * 32 ticks in the creation time and left the attribute field zero. */
  memset(v, 0, 48u);
  ntf_st32(v + 0x20u, 0x20u); /* FILE_ATTRIBUTE_ARCHIVE */
  if (!ntf_attr_room(off, ntf_align8(NTFS_ATTR_HDR + 48u))) {
    return -1;
  }
  off += ntf_put_attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  /* FILE_NAME. */
  memset(v, 0, sizeof(v));
  vlen = ntf_filename_value(v, parent, name, is_dir, size, 1u);
  if (!ntf_attr_room(off, ntf_align8(NTFS_ATTR_HDR + vlen))) {
    return -1;
  }
  off += ntf_put_attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, vlen);

  if (!is_dir) {
    /* The 700-byte reservation is only a convenience for growing the first
     * write in place. With a long FILE_NAME it may not fit beside it, in
     * which case the attribute is stored at its exact value length; if even
     * that does not fit, the data goes to clusters like any larger file. */
    UINT32 res_total = ntf_align8(NTFS_ATTR_HDR + data_len);
    if (data_len <= 700u && ntf_attr_room(off, res_total)) {
      UINT32 cap = data_len;
      if (ntf_attr_room(off, ntf_align8(NTFS_ATTR_HDR + 700u))) {
        cap = 700u;
      }
      off += ntf_put_attr_resident_cap(rec, off, NTFS_AT_DATA, id++, data,
                                       data_len, cap);
    } else {
      UINT64 clusters = (data_len + fs->cluster_size - 1u) / fs->cluster_size;
      UINT64 lcn = 0u;
      UINT64 done = 0u;
      UINT64 ci;
      UINT8 *cb;
      /* One run with 8-byte length/offset fields is the largest form. Check
       * before allocating clusters so refusing cannot leak them. */
      if (!ntf_attr_room(off, ntf_align8(0x40u + 1u + 8u + 8u + 1u))) {
        return -1;
      }
      if (ntf_cluster_alloc(fs, clusters, &lcn) != 0) {
        return -1;
      }
      /* The caller owns `data_len` bytes - install.c hands over a kmalloc
       * of exactly that size. Writing whole clusters straight from it read
       * up to cluster_size-1 bytes past the end (a 4100-byte payload on a
       * 4 KiB-cluster volume made the driver read 8192 bytes: the host
       * probe took a SIGSEGV) and stored that memory as the last cluster's
       * slack. Pad each cluster from a zeroed buffer instead. */
      cb = (UINT8 *)kmalloc(fs->cluster_size);
      if (cb == NULL) {
        return -1;
      }
      for (ci = 0u; ci < clusters; ci++) {
        UINT32 n = (data_len > done) ? (UINT32)(data_len - done) : 0u;
        if (n > fs->cluster_size) {
          n = fs->cluster_size;
        }
        memset(cb, 0, fs->cluster_size);
        if (n != 0u && data != NULL) {
          memcpy(cb, data + done, n);
        }
        if (ntf_write_clusters(fs, lcn + ci, 1u, cb) != 0) {
          kfree(cb);
          return -1;
        }
        done += n;
      }
      kfree(cb);
      off += ntf_put_attr_nonres(rec, off, NTFS_AT_DATA, id++, lcn, clusters,
                                 data_len, clusters * fs->cluster_size);
    }
  } else {
    UINT64 idx_lcn = 0u;
    UINT64 idx_clusters;
    UINT8 *block = NULL;
    UINT32 rsize = fs->index_record_size;

    /* INDEX_ROOT (0x38 value), INDEX_ALLOCATION (worst one-run form) and
     * BITMAP (8 bytes) all have to fit before any block is allocated. */
    if (!ntf_attr_room(off, ntf_align8(NTFS_ATTR_HDR + 0x38u) + 88u + 32u)) {
      return -1;
    }
    /* One index record, which is not always one cluster: on a volume with
     * 64 KiB clusters sixteen records share a cluster and this must still
     * write a whole record, not a whole cluster at some other record's
     * expense. */
    if (rsize < NTFS_RECORD_SIZE) {
      rsize = fs->cluster_size;
    }
    idx_clusters = (rsize + fs->cluster_size - 1u) / fs->cluster_size;
    if (ntf_cluster_alloc(fs, idx_clusters, &idx_lcn) != 0) {
      return -1;
    }
    block = (UINT8 *)kmalloc(rsize);
    if (block == NULL) {
      (void)ntf_cluster_free(fs, idx_lcn, idx_clusters);
      return -1;
    }
    ntf_indx_init(block, rsize, 0u);
    if (ntf_indx_fixup(block, rsize, 1) != 0) {
      kfree(block);
      (void)ntf_cluster_free(fs, idx_lcn, idx_clusters);
      return -1;
    }
    {
      /* Pad to whole clusters so the write covers the whole allocation. */
      UINT8 *io = (UINT8 *)kmalloc(idx_clusters * fs->cluster_size);

      if (io == NULL) {
        kfree(block);
        (void)ntf_cluster_free(fs, idx_lcn, idx_clusters);
        return -1;
      }
      memset(io, 0, (UINT32)(idx_clusters * fs->cluster_size));
      memcpy(io, block, rsize);
      if (ntf_write_clusters(fs, idx_lcn, idx_clusters, io) != 0) {
        kfree(io);
        kfree(block);
        (void)ntf_cluster_free(fs, idx_lcn, idx_clusters);
        return -1;
      }
      kfree(io);
    }
    kfree(block);

    /* INDEX_ROOT points at block 0; the entries live in INDEX_ALLOCATION. */
    memset(v, 0, 0x38u);
    ntf_st32(v, NTFS_AT_FILE_NAME);
    ntf_st32(v + 4, 1u);
    ntf_st32(v + 8, rsize);
    v[0x0C] = (UINT8)idx_clusters;
    ntf_st32(v + 0x10, 0x10u);
    ntf_st32(v + 0x14, 0x28u);
    ntf_st32(v + 0x18, 0x28u);
    v[0x1C] = 1u; /* has index allocation */
    ntf_st16(v + 0x20 + 8u, 0x18u);
    ntf_st16(v + 0x20 + 10u, 0u);
    ntf_st16(v + 0x20 + 12u, NTFS_IDX_HAS_CHILD | NTFS_IDX_LAST);
    ntf_st64(v + 0x30, 0u); /* child VCN 0 */
    off += ntf_put_attr_resident(rec, off, NTFS_AT_INDEX_ROOT, id++, v,
                                 0x38u);
    off += ntf_put_attr_nonres(rec, off, NTFS_AT_INDEX_ALLOC, id++, idx_lcn,
                               idx_clusters, rsize,
                               idx_clusters * fs->cluster_size);
    memset(v, 0, 8u);
    v[0] = 1u; /* block 0 in use */
    off += ntf_put_attr_resident(rec, off, NTFS_AT_BITMAP, id++, v, 8u);
  }

  /* End marker. */
  if (off + 8u > NTFS_RECORD_SIZE) {
    return -1;
  }
  ntf_st32(rec + off, NTFS_AT_END);
  ntf_st32(rec + off + 4, 0u);
  off += 8u;
  ntf_st32(rec + 0x18, off);
  /* Every time in this record is still zero at this point: $STANDARD_INFORMATION
   * is built empty and $FILE_NAME only gets parent ref + sizes. That is what a
   * file made here looked like on Windows - created/accessed/modified all
   * 1601-01-01 - so stamp the new name with the current time before it is
   * published. A volume with no clock keeps the zeros rather than lying. */
  ntf_record_stamp(rec, ntf_now_filetime(), 1);
  return ntfs_record_write(fs, recno, rec);
}

/* One index entry whose key is the FILE_NAME attribute for `name`. Both the
 * entry size and the key length are counted in UTF-16 units (see
 * ntf_name_units), so the declared key is exactly the bytes copied into it.
 * Over-long names are refused by the callers; the clamp here only keeps the
 * sizing off the end of the key buffer if one ever gets through. */
static UINT32 ntf_entry_len(const char *name) {
  UINT32 units = ntf_name_units(name);

  if (units > NTFS_NAME_MAX) {
    units = NTFS_NAME_MAX;
  }
  return ntf_align8(0x10u + 0x42u + units * 2u);
}

static UINT32 ntf_entry_build(UINT8 *dst, UINT32 dir, const char *name,
                              UINT32 rec, UINT8 is_dir, UINT64 size) {
  UINT32 elen = ntf_entry_len(name);
  UINT32 keylen;
  UINT64 now = ntf_now_filetime();
  UINT8  key[0x42u + NTFS_NAME_MAX * 2u];

  memset(dst, 0, elen);
  ntf_st64(dst, ntf_ref_make(rec, 1u));
  ntf_st16(dst + 8, (UINT16)elen);
  memset(key, 0, sizeof(key));
  /* The key length is what the FILE_NAME value actually is, not a second
   * guess at it: the old code multiplied the UTF-8 byte count by two and
   * copied that many bytes out of a 255-unit buffer. */
  keylen = ntf_filename_value(key, dir, name, is_dir, size, 1u);
  /* An index entry is a FILE_NAME value with its own four times, and a
   * directory listing is served from these - Explorer and `ls` read the entry
   * in the parent, not the record. They were left zero, so a file created a
   * moment ago still listed as 1601-01-01 in its parent even after the record
   * itself started carrying real times. A new entry is born now. */
  if (now != 0u) {
    ntf_st64(key + 0x08, now); /* created */
    ntf_st64(key + 0x10, now); /* modified */
    ntf_st64(key + 0x18, now); /* MFT changed */
    ntf_st64(key + 0x20, now); /* accessed */
  }
  ntf_st16(dst + 10, (UINT16)keylen);
  memcpy(dst + 0x10, key, keylen);
  return elen;
}

static int ntf_index_block_update(ntfs_fs_t *fs, UINT32 dir, UINT32 vcn,
                                  UINT8 *blk, UINT32 rsize,
                                  const char *add_name, UINT32 add_rec,
                                  UINT8 add_dir, UINT64 add_size,
                                  const char *remove_name) {
  UINT8 *h = blk + 0x18;
  UINT32 base = ntf_le32(h);
  UINT32 total = ntf_le32(h + 4);
  UINT8  nv[NTFS_CLUSTER_SIZE];
  UINT32 nvlen = base;
  UINT32 at = base;
  UINT32 add_len = 0u;
  const char *why;
  int    added = 0;

  if (rsize > NTFS_CLUSTER_SIZE || rsize < 0x18u) {
    return -1;
  }
  why = ntf_index_geom(h, base, total, rsize - 0x18u);
  if (why != NULL) {
    return ntf_index_write_refuse(why);
  }
  memset(nv, 0, sizeof(nv));
  /* Preserve the block header, then rebuild the entry list. */
  memcpy(nv, h, base);
  if (add_name != NULL) {
    add_len = ntf_entry_len(add_name);
  }
  while (at + 0x10u <= base + total && at + 0x10u <= rsize - 0x18u) {
    const UINT8 *e = h + at;
    UINT32 elen = ntf_le16(e + 8);
    UINT16 flags = ntf_le16(e + 12);
    const UINT8 *key = e + 0x10;
    UINT32 keylen = ntf_le16(e + 10);
    char    name[NTFS_NAME_UTF8_MAX];
    int     have_name = 0;
    int     drop = 0;

    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if (elen < 0x10u) {
      return ntf_index_write_refuse("length 0");
    }
    if (keylen >= 0x42u &&
        (remove_name != NULL || (add_name != NULL && added == 0))) {
      ntf_name_from_u16(key + 0x42, key[0x40], name, sizeof(name));
      have_name = 1;
    }
    if (remove_name != NULL && have_name != 0 &&
        ntf_name_cmp(fs, name, remove_name) == 0) {
      drop = 1;
    }
    if (!drop) {
      /* An NTFS index is sorted by the same collation used to compare:
       * appending turned every create into an out-of-order index, which
       * Windows reports as damage. Insert where the name belongs. */
      if (add_name != NULL && added == 0 && have_name != 0 &&
          ntf_name_cmp(fs, add_name, name) < 0) {
        if (nvlen + add_len + 0x10u > sizeof(nv)) {
          return -1;
        }
        (void)ntf_entry_build(nv + nvlen, dir, add_name, add_rec, add_dir,
                              add_size);
        nvlen += add_len;
        added = 1;
      }
      if (nvlen + elen + 0x10u > sizeof(nv)) {
        return -1;
      }
      memcpy(nv + nvlen, e, elen);
      nvlen += elen;
    }
    at += elen;
  }
  if (add_name != NULL && added == 0) {
    if (nvlen + add_len + 0x10u > sizeof(nv)) {
      return -1;
    }
    (void)ntf_entry_build(nv + nvlen, dir, add_name, add_rec, add_dir,
                          add_size);
    nvlen += add_len;
  }
  {
    UINT8 *e = nv + nvlen;
    memset(e, 0, 0x10u);
    ntf_st16(e + 8, 0x10u);
    ntf_st16(e + 12, NTFS_IDX_LAST);
    nvlen += 0x10u;
  }
  if (nvlen > rsize - 0x18u) {
    return -1;
  }
  memcpy(h, nv, nvlen);
  ntf_st32(h + 4, nvlen - base);
  return ntf_indx_write(fs, dir, vcn, blk, rsize);
}

/* ---- routing a write into a one-level index tree --------------------- */

static void ntf_name_copy(char *dst, const char *src, UINT32 cap) {
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  while (src[i] != '\0' && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

/* $INDEX_ROOT of a directory whose entries live in INDX records keeps one
 * named separator per child: the child under a separator holds the names that
 * sort before it and after the separator in front of it. The reader already
 * walks such a tree flat, but every write used to be refused unless the whole
 * index was one record, so a folder that Windows had grown past one record
 * could not be written to at all - no create, no delete, no rename.
 *
 * This finds the record that owns `name`. Shapes that cannot be routed are
 * still refused rather than guessed at: a child with no separator (nothing
 * says which names it holds), a name that is a separator itself (that entry
 * lives in the root, not in a leaf), and a name that sorts past the last
 * separator (the tree says no record holds it).
 *
 * 0 = routed into *vcn_out with open bounds (lo, hi], 1 = the name is a root
 * separator, -1 = not routable. */
static int ntf_leaf_route(ntfs_fs_t *fs, const UINT8 *v, UINT32 vlen,
                          const char *name, UINT32 *vcn_out, char *lo,
                          int *have_lo, char *hi, int *have_hi) {
  UINT32 base;
  UINT32 total;
  UINT32 at;
  UINT32 end;
  char   prev[NTFS_NAME_UTF8_MAX];
  int    have_prev = 0;
  int    found = 0;

  if (name == NULL || name[0] == '\0') {
    return -1;
  }

  total = ntf_le32(v + 0x14);
  base = 0x10u + ntf_le32(v + 0x10);
  if (ntf_index_geom(v, base, total, vlen) != NULL) {
    return -1;
  }
  end = (total > vlen - base) ? vlen : base + total;
  *have_lo = 0;
  *have_hi = 0;
  for (at = base; at + 0x10u <= end;) {
    const UINT8 *e = v + at;
    UINT32       elen = ntf_le16(e + 8);
    UINT32       keylen = ntf_le16(e + 10);
    UINT16       flags = ntf_le16(e + 12);
    char         key[NTFS_NAME_UTF8_MAX];
    int          have_key = 0;

    if (elen < 0x10u) {
      return -1;
    }
    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if (keylen >= 0x42u && keylen >= 0x42u + (UINT32)e[0x10u + 0x40u] * 2u) {
      ntf_name_from_u16(e + 0x10u + 0x42u, e[0x10u + 0x40u], key, sizeof(key));
      have_key = 1;
    }
    if (have_key != 0 && ntf_name_cmp(fs, name, key) == 0) {
      return 1;
    }
    if ((flags & NTFS_IDX_HAS_CHILD) != 0u) {
      if (have_key == 0) {
        return -1; /* a child nobody bounds: cannot tell what it holds */
      }
      if (found == 0 && ntf_name_cmp(fs, name, key) < 0) {
        *vcn_out = (UINT32)ntf_le64(e + 0x10u + keylen);
        if (have_prev != 0) {
          *have_lo = 1;
          ntf_name_copy(lo, prev, NTFS_NAME_UTF8_MAX);
        }
        *have_hi = 1;
        ntf_name_copy(hi, key, NTFS_NAME_UTF8_MAX);
        found = 1;
      }
    }
    if (have_key != 0) {
      ntf_name_copy(prev, key, NTFS_NAME_UTF8_MAX);
      have_prev = 1;
    }
    at += elen;
  }
  return found != 0 ? 0 : -1;
}

/* 1 when any entry of this record points at a child of its own, i.e. the tree
 * is more than one level deep and one record is not the whole answer. 0 when
 * the record is a leaf, -1 when its entry list cannot be trusted. */
static int ntf_leaf_has_children(const UINT8 *blk, UINT32 rsize) {
  const UINT8 *h = blk + 0x18;
  UINT32       base = ntf_le32(h);
  UINT32       total = ntf_le32(h + 4);
  UINT32       at;
  UINT32       end;

  if (ntf_index_geom(h, base, total, rsize - 0x18u) != NULL) {
    return -1;
  }
  end = (total > rsize - 0x18u - base) ? rsize - 0x18u : base + total;
  for (at = base; at + 0x10u <= end;) {
    const UINT8 *e = h + at;
    UINT32       elen = ntf_le16(e + 8);

    if ((ntf_le16(e + 12) & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if ((ntf_le16(e + 12) & NTFS_IDX_HAS_CHILD) != 0u) {
      return 1;
    }
    at += elen;
  }
  return 0;
}

typedef struct {
  ntfs_fs_t  *fs;
  const char *want;
  int         found;
} ntf_want_t;

static int ntf_want_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                       UINT64 size) {
  ntf_want_t *w = (ntf_want_t *)arg;

  (void)rec;
  (void)is_dir;
  (void)size;
  if (ntf_name_cmp(w->fs, name, w->want) == 0) {
    w->found = 1;
    return 1;
  }
  return 0;
}

typedef struct {
  UINT32 rec;
  int    found;
} ntf_rec_t;

static int ntf_rec_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                      UINT64 size) {
  ntf_rec_t *h = (ntf_rec_t *)arg;

  (void)name;
  (void)is_dir;
  (void)size;
  if (rec == h->rec) {
    h->found = 1;
    return 1;
  }
  return 0;
}

typedef struct {
  ntfs_fs_t  *fs;
  const char *lo;
  const char *hi;
  int         have_lo;
  int         have_hi;
  int         bad;
} ntf_range_t;static int ntf_range_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                        UINT64 size) {
  ntf_range_t *r = (ntf_range_t *)arg;

  (void)rec;
  (void)is_dir;
  (void)size;
  if (r->have_lo != 0 && ntf_name_cmp(r->fs, name, r->lo) <= 0) {
    r->bad = 1;
    return 1;
  }
  if (r->have_hi != 0 && ntf_name_cmp(r->fs, name, r->hi) >= 0) {
    r->bad = 1;
    return 1;
  }
  return 0;
}

/* One write into a single-level, multi-record index tree: route the name to
 * the record that owns it and rebuild only that record. The root's separators
 * never move, which is exactly why this is safe without a tree editor - and
 * why a record whose entries no longer fit, a name the root itself holds, or a
 * second level is refused instead of patched. */
static int ntf_index_leaf_update(ntfs_fs_t *fs, UINT32 dir, const UINT8 *v,
                                 UINT32 vlen, UINT32 rsize,
                                 const char *add_name, UINT32 add_rec,
                                 UINT8 add_dir, UINT64 add_size,
                                 const char *remove_name) {
  const char  *op = (remove_name != NULL) ? remove_name : add_name;
  char         lo[NTFS_NAME_UTF8_MAX];
  char         hi[NTFS_NAME_UTF8_MAX];
  int          have_lo = 0;
  int          have_hi = 0;
  UINT32       vcn = 0u;
  UINT32       nrec;
  ntfs_attr_t  ia;
  UINT8       *blk;
  const UINT8 *h;
  int          rc;

  rc = ntf_leaf_route(fs, v, vlen, op, &vcn, lo, &have_lo, hi, &have_hi);
  if (rc == 1) {
    kputs("[NTFS] index name is a separator in $INDEX_ROOT; write refused\n");
    return -1;
  }
  if (rc != 0) {
    kputs("[NTFS] index tree cannot be routed; write refused\n");
    return -1;
  }
  if (rsize > NTFS_CLUSTER_SIZE) {
    kputs("[NTFS] index record larger than 4 KiB; write refused\n");
    return -1;
  }
  nrec = ntf_indx_records(fs, dir, rsize);
  if (vcn >= nrec) {
    kputs("[NTFS] separator points past $INDEX_ALLOCATION; write refused\n");
    return -1;
  }
  blk = (UINT8 *)kmalloc(rsize);
  if (blk == NULL) {
    return -1;
  }
  if (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &ia) != 0 ||
      !ia.non_resident || ntf_indx_record_read(fs, &ia, rsize, vcn, blk) != 0) {
    kfree(ia.value);
    kfree(blk);
    kputs("[NTFS] index record unreadable; write refused\n");
    return -1;
  }
  kfree(ia.value);
  rc = ntf_leaf_has_children(blk, rsize);
  if (rc != 0) {
    kfree(blk);
    kputs("[NTFS] index tree is deeper than one level; write refused\n");
    return -1;
  }
  h = blk + 0x18;
  {
    ntf_range_t rg;

    rg.fs = fs;
    rg.lo = lo;
    rg.hi = hi;
    rg.have_lo = have_lo;
    rg.have_hi = have_hi;
    rg.bad = 0;
    if (ntf_index_scan(h, ntf_le32(h), ntf_le32(h + 4), rsize - 0x18u,
                       ntf_range_cb, &rg) < 0) {
      kfree(blk);
      return -1;
    }
    if (rg.bad != 0) {
      /* A leaf holding a name outside the range its own separator declares is
       * not a leaf this driver understands. Rewriting it would spread the
       * inconsistency; refuse and leave the volume as it was. */
      kfree(blk);
      kputs("[NTFS] index record holds a name outside its separator range; "
            "write refused\n");
      return -1;
    }
  }
  if (remove_name != NULL) {
    ntf_want_t want;

    want.fs = fs;
    want.want = remove_name;
    want.found = 0;
    if (ntf_index_scan(h, ntf_le32(h), ntf_le32(h + 4), rsize - 0x18u,
                       ntf_want_cb, &want) < 0) {
      kfree(blk);
      return -1;
    }
    if (want.found == 0) {
      /* The routing said this record owns the name and the record disagrees.
       * Rebuilding it would rewrite a list that never held the name and
       * report the removal as done. */
      kfree(blk);
      kputs("[NTFS] index name is not in the record its separator names; "
            "write refused\n");
      return -1;
    }
  }
  rc = ntf_index_block_update(fs, dir, vcn, blk, rsize, add_name, add_rec,
                              add_dir, add_size, remove_name);
  kfree(blk);
  return rc;
}

/* Rebuild the root index with `add` inserted (or `remove_name` removed). */
static int ntf_index_update(ntfs_fs_t *fs, UINT32 dir, const char *add_name,
                            UINT32 add_rec, UINT8 add_dir, UINT64 add_size,
                            const char *remove_name) {
  UINT8        rec[NTFS_RECORD_SIZE];
  UINT32       vlen = 0u;
  const UINT8 *v;
  UINT8        nv[NTFS_RECORD_SIZE];
  UINT32       nvlen = 0u;
  UINT32       entries_off;
  UINT32       total;
  UINT32       at;
  UINT32       attr_off = 0u;
  UINT32       attr_len = 0u;
  UINT32       used;
  UINT32       add_len = 0u;
  UINT32       rsize;
  const char  *why;
  int          added = 0;
  UINT8       *blk = NULL;
  ntfs_attr_t  ia;
  int          have_ia;
  int          rc;

  if (ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  v = ntf_index_root_value(rec, &vlen);
  if (v == NULL || vlen < 0x30u) {
    return -1;
  }
  rsize = ntf_index_block_size(v, vlen, fs->index_record_size);
  have_ia = (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &ia) == 0 &&
             ia.non_resident && ia.n_runs != 0u);
  kfree(ia.value);
  if (have_ia) {
    UINT32 nrec = ntf_indx_records(fs, dir, rsize);

    /* A tree with more than one record used to be refused whole, so every
     * write into a directory Windows had grown past one record failed. The
     * common shape - one level, one named separator per child - is routed to
     * the record that owns the name instead; what cannot be routed still is
     * refused (see ntf_index_leaf_update). */
    if (nrec != 1u) {
      return ntf_index_leaf_update(fs, dir, v, vlen, rsize, add_name, add_rec,
                                   add_dir, add_size, remove_name);
    }
    if (rsize > NTFS_CLUSTER_SIZE) {
      kputs("[NTFS] index record larger than 4 KiB; write refused\n");
      return -1;
    }
    blk = (UINT8 *)kmalloc(rsize);
    if (blk == NULL || ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &ia) != 0 ||
        ntf_indx_record_read(fs, &ia, rsize, 0u, blk) != 0) {
      kfree(blk);
      kfree(ia.value);
      /* The directory does have $INDEX_ALLOCATION, so falling back to the
       * resident root would leave the root and the block disagreeing. */
      kputs("[NTFS] index record 0 unreadable; write refused\n");
      return -1;
    }
    kfree(ia.value);
    rc = ntf_index_block_update(fs, dir, 0u, blk, rsize, add_name, add_rec,
                                add_dir, add_size, remove_name);
    kfree(blk);
    return rc;
  }
  entries_off = ntf_le32(v + 0x10);
  total = ntf_le32(v + 0x14);
  /* The root states where its entries start and how many bytes they take;
   * both were used as-is. A start past the value made the rebuild copy the
   * bytes behind the attribute and a zero length made it drop every entry,
   * and either way the shortened index was written back as a success. */
  why = ntf_index_geom(v, 0x10u + entries_off, total, vlen);
  if (why != NULL) {
    return ntf_index_write_refuse(why);
  }
  memcpy(nv, v, 0x10u + entries_off);
  nvlen = 0x10u + entries_off;
  at = 0x10u + entries_off;
  if (add_name != NULL) {
    add_len = ntf_entry_len(add_name);
  }

  while (at + 0x10u <= 0x10u + total && at + 0x10u <= vlen) {
    const UINT8 *e = v + at;
    UINT32 elen = ntf_le16(e + 8);
    UINT16 flags = ntf_le16(e + 12);
    const UINT8 *key = e + 0x10;
    UINT32 keylen = ntf_le16(e + 10);
    char    name[NTFS_NAME_UTF8_MAX];
    int     have_name = 0;
    int     drop = 0;

    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if (elen < 0x10u) {
      return ntf_index_write_refuse("length 0");
    }
    name[0] = '\0';
    if (keylen >= 0x42u &&
        (remove_name != NULL || (add_name != NULL && added == 0))) {
      ntf_name_from_u16(key + 0x42, key[0x40], name, sizeof(name));
      have_name = 1;
    }
    if (remove_name != NULL && have_name != 0 &&
        ntf_name_cmp(fs, name, remove_name) == 0) {
      drop = 1;
    }
    if (!drop) {
      /* Sorted insert, as in the INDX block path above. */
      if (add_name != NULL && added == 0 && have_name != 0 &&
          ntf_name_cmp(fs, add_name, name) < 0) {
        if (nvlen + add_len > sizeof(nv) - 0x30u) {
          return -1;
        }
        (void)ntf_entry_build(nv + nvlen, dir, add_name, add_rec, add_dir,
                              add_size);
        nvlen += add_len;
        added = 1;
      }
      if (nvlen + elen > sizeof(nv) - 0x30u) {
        return -1;
      }
      memcpy(nv + nvlen, e, elen);
      nvlen += elen;
    }
    at += elen;
  }

  if (add_name != NULL && added == 0) {
    if (nvlen + add_len > sizeof(nv) - 0x30u) {
      return -1;
    }
    (void)ntf_entry_build(nv + nvlen, dir, add_name, add_rec, add_dir,
                          add_size);
    nvlen += add_len;
  }

  /* Last entry. */
  {
    UINT8 *e = nv + nvlen;
    memset(e, 0, 0x10u);
    ntf_st16(e + 8, 0x10u);
    ntf_st16(e + 12, NTFS_IDX_LAST);
    nvlen += 0x10u;
  }
  /* Length of the entries themselves, counted from where they start: the old
   * value counted from the value start, one header too far, so every root this
   * wrote declared 0x10 bytes more entries than it held. */
  ntf_st32(nv + 0x14, nvlen - (0x10u + entries_off));
  ntf_st32(nv + 0x18, nvlen - (0x10u + entries_off));

  /* Replace the INDEX_ROOT attribute value in the record. */
  {
    UINT32 off = ntf_rec_attr_off(rec);
    used = ntf_le32(rec + 0x18);
    while (off + NTFS_ATTR_HDR <= used) {
      UINT32 t = ntf_le32(rec + off);
      UINT32 len = ntf_le32(rec + off + 4);
      if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
        break;
      }
      if (t == NTFS_AT_INDEX_ROOT && rec[off + 9] == 0u) {
        attr_off = off;
        attr_len = len;
        break;
      }
      off += len;
    }
  }
  if (attr_off == 0u) {
    return -1;
  }
  {
    UINT32 new_attr = ntf_align8(NTFS_ATTR_HDR + nvlen);
    UINT32 tail = used - (attr_off + attr_len);

    if (attr_off + new_attr + tail > NTFS_RECORD_SIZE) {
      return -1;
    }
    ntf_memmove(rec + attr_off + new_attr, rec + attr_off + attr_len, tail);
    memset(rec + attr_off, 0, new_attr);
    ntf_st32(rec + attr_off, NTFS_AT_INDEX_ROOT);
    ntf_st32(rec + attr_off + 4, new_attr);
    ntf_st16(rec + attr_off + 0x0E, 3u);
    ntf_st32(rec + attr_off + 0x10, nvlen);
    ntf_st16(rec + attr_off + 0x14, NTFS_ATTR_HDR);
    memcpy(rec + attr_off + NTFS_ATTR_HDR, nv, nvlen);
    ntf_st32(rec + 0x18, used - attr_len + new_attr);
  }
  return ntfs_record_write(fs, dir, rec);
}

int ntf_index_add(ntfs_fs_t *fs, UINT32 dir, UINT32 rec, const char *name,
                  UINT8 is_dir, UINT64 size) {
  return ntf_index_update(fs, dir, name, rec, is_dir, size, NULL);
}

int ntf_index_remove(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  return ntf_index_update(fs, dir, NULL, 0u, 0u, 0u, name);
}

/* ---- public directory operations ------------------------------------- */

/* A directory's own record is not part of its index update: adding a name
 * rewrites $I30 in that record, but the four times in $STANDARD_INFORMATION
 * were left at whatever they were, so a directory never showed that anything
 * had happened inside it. The write is best effort - the name is already in
 * place by the time this runs, so a failure here must not turn a landed create
 * into a reported failure; it is logged instead. */
static void ntf_dir_stamp(ntfs_fs_t *fs, UINT32 dir) {
  if (ntf_dir_touch(fs, dir) != 0) {
    kputs("[NTFS] directory time not updated for record ");
    kputs_hex(dir);
    kputs("\n");
  }
}

static UINT32 ntf_new_record(ntfs_fs_t *fs, UINT32 dir, const char *name,
                             UINT8 is_dir) {
  UINT32 rec = 0u;

  if (!ntf_name_fits(name)) {
    return 0u;
  }
  if (ntfs_record_alloc(fs, &rec) != 0) {
    return 0u;
  }
  if (ntf_record_build(fs, rec, (UINT16)(NTFS_REC_IN_USE |
                                        (is_dir ? NTFS_REC_DIR : 0u)),
                       name, dir, is_dir, NULL, 0u) != 0) {
    (void)ntfs_record_free(fs, rec);
    return 0u;
  }
  if (ntf_index_add(fs, dir, rec, name, is_dir, 0u) != 0) {
    (void)ntfs_record_free(fs, rec);
    return 0u;
  }
  /* A new directory needs its own "." and ".." entries. Their return values
   * used to be discarded: a write of either entry that did not land still
   * returned this record, so mkdir reported success for a directory that is
   * listed by its parent but has no "." or ".." at all. Undo the entries and
   * the parent's name before giving the record back when either write fails. */
  if (is_dir) {
    if (ntf_index_add(fs, rec, rec, ".", 1u, 0u) != 0) {
      goto undo;
    }
    if (ntf_index_add(fs, rec, dir, "..", 1u, 0u) != 0) {
      (void)ntf_index_remove(fs, rec, ".");
      goto undo;
    }
    ntf_dir_stamp(fs, dir);
    return rec;
  undo:
    /* Remove the parent's name before releasing the record: if that write
     * fails the record is still referenced, so it must not be freed. */
    if (ntf_index_remove(fs, dir, name) != 0) {
      return rec;
    }
    (void)ntfs_record_free(fs, rec);
    return 0u;
  }
  ntf_dir_stamp(fs, dir);
  return rec;
}

UINT32 ntfs_creat(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 have = 0u;

  if (name == NULL || name[0] == '\0') {
    return 0u;
  }
  if (ntf_lookup_rec(fs, dir, name, &have) != 0 || have != 0u) {
    return 0u;
  }
  return ntf_new_record(fs, dir, name, 0u);
}

UINT32 ntfs_create_with_data(ntfs_fs_t *fs, UINT32 dir, const char *name,
                             const UINT8 *data, UINT32 len) {
  UINT32 rec = 0u;
  UINT32 have = 0u;

  if (name == NULL || name[0] == '\0') {
    return 0u;
  }
  if (ntf_lookup_rec(fs, dir, name, &have) != 0 || have != 0u) {
    return 0u;
  }
  if (ntfs_record_alloc(fs, &rec) != 0) {
    return 0u;
  }
  if (ntf_record_build(fs, rec, NTFS_REC_IN_USE, name, dir, 0u, data, len) !=
      0) {
    (void)ntfs_record_free(fs, rec);
    return 0u;
  }
  if (ntf_index_add(fs, dir, rec, name, 0u, len) != 0) {
    (void)ntfs_record_free(fs, rec);
    return 0u;
  }
  ntf_dir_stamp(fs, dir);
  return rec;
}

UINT32 ntfs_mkdir(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 have = 0u;

  if (name == NULL || name[0] == '\0') {
    return 0u;
  }
  if (ntf_lookup_rec(fs, dir, name, &have) != 0 || have != 0u) {
    return 0u;
  }
  return ntf_new_record(fs, dir, name, 1u);
}

static int ntf_record_release(ntfs_fs_t *fs, UINT32 rec, int free_it);

typedef struct {
  UINT32 count;
} ntf_kid_ctx_t;

static int ntf_kid_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                      UINT64 size) {
  ntf_kid_ctx_t *c = (ntf_kid_ctx_t *)arg;

  (void)rec;
  (void)is_dir;
  (void)size;
  if (name == NULL) {
    return 0;
  }
  if (name[0] == '.' &&
      (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
    return 0;
  }
  c->count++;
  return 1;
}

/* A directory is empty when its index holds nothing but "." and "..". The VFS
 * checks this before it calls, but a back end that removes the name anyway
 * orphans every child record and every cluster they own, so it checks too. */
static int ntf_dir_is_empty(ntfs_fs_t *fs, UINT32 dir, UINT32 *count) {
  ntf_kid_ctx_t c;

  c.count = 0u;
  if (ntf_index_walk(fs, dir, ntf_kid_cb, &c) != 0) {
    return -1;
  }
  *count = c.count;
  return 0;
}

/* Locate the unnamed $FILE_NAME attribute of a record. Returns its offset, or
 * 0 when the record does not have exactly the shape this driver writes. */
static UINT32 ntf_fn_attr(const UINT8 *rec, UINT32 *alen_out, UINT32 *vlen_out,
                          UINT32 *voff_out) {
  UINT32 off = ntf_rec_attr_off(rec);
  UINT32 used = ntf_le32(rec + 0x18);

  if (used > NTFS_RECORD_SIZE) {
    return 0u;
  }
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(rec + off);
    UINT32 len = ntf_le32(rec + off + 4);
    UINT32 voff;
    UINT32 vlen;

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR || off + len > used) {
      break;
    }
    if (t == NTFS_AT_FILE_NAME && rec[off + 9] == 0u) {
      voff = off + ntf_le16(rec + off + 0x14);
      vlen = ntf_le32(rec + off + 0x10);
      if (vlen < 0x42u || voff < off + NTFS_ATTR_HDR ||
          voff > NTFS_RECORD_SIZE || vlen > NTFS_RECORD_SIZE - voff) {
        return 0u;
      }
      if (alen_out != NULL) {
        *alen_out = len;
      }
      if (vlen_out != NULL) {
        *vlen_out = vlen;
      }
      if (voff_out != NULL) {
        *voff_out = voff;
      }
      return off;
    }
    off += len;
  }
  return 0u;
}

/* Rewrite the record's own $FILE_NAME: the parent it names and the name. Both
 * live in the record, not only in the parent's index, and ".." is resolved
 * from the parent field here - so a rename that moved only the index entry
 * left the record claiming its old name and its old parent. The attribute can
 * change length, so the tail moves and attributes stay 8-byte aligned. */
static int ntf_record_rekey(ntfs_fs_t *fs, UINT32 rec, UINT32 parent,
                            const char *name) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT8  out[NTFS_RECORD_SIZE];
  UINT8  val[0x42u + NTFS_NAME_MAX * 2u];
  UINT32 off;
  UINT32 used;
  UINT32 alen = 0u;
  UINT32 vlen = 0u;
  UINT32 voff = 0u;
  UINT32 n = 0u;
  UINT32 nvlen;
  UINT32 nal;

  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  off = ntf_fn_attr(buf, &alen, &vlen, &voff);
  if (off == 0u || vlen > sizeof(val)) {
    return -1;
  }
  used = ntf_le32(buf + 0x18);
  memcpy(val, buf + voff, vlen);
  ntf_st64(val, (UINT64)parent);
  ntf_name_to_u16(name, val + 0x42, &n, NTFS_NAME_MAX * 2u);
  val[0x40] = (UINT8)n;
  nvlen = 0x42u + n * 2u;
  nal = ntf_align8(NTFS_ATTR_HDR + nvlen);
  if (used - alen + nal + 8u > NTFS_RECORD_SIZE) {
    return -1;
  }
  /* Attributes stay 8-byte aligned. No memmove in freestanding code: rebuild
   * the record around the resized attribute instead. */
  memset(out, 0, sizeof(out));
  memcpy(out, buf, off);
  memcpy(out + off, buf + off, NTFS_ATTR_HDR);
  ntf_st32(out + off + 4, nal);
  ntf_st32(out + off + 0x10, nvlen);
  ntf_st16(out + off + 0x14, NTFS_ATTR_HDR);
  memcpy(out + off + NTFS_ATTR_HDR, val, nvlen);
  memcpy(out + off + nal, buf + off + alen, used - (off + alen));
  ntf_st32(out + 0x18, used - alen + nal);
  return ntfs_record_write(fs, rec, out);
}

/* Move the two size fields of one index entry when it names `rec`. An index
 * entry repeats the FILE_NAME key, and a listing answers from this copy, so a
 * file written past its creation length kept showing its old size (Windows
 * showed 0 bytes for a file it had just been handed). Sizes only grow here: a
 * write never shortens a file, and lowering the copy would disagree with
 * $DATA the other way. */
static int ntf_index_patch_one(UINT8 *e, UINT32 rec, UINT64 alloc,
                               UINT64 real, int shrink) {
  UINT8 *key = e + 0x10;
  UINT64 now;

  if (ntf_le16(e + 10) < 0x42u || ntf_record_from_ref(ntf_le64(e)) != rec) {
    return 0;
  }
  /* A write can only make a file longer; a truncate has to make the entry
   * smaller, or `ls` keeps printing the size the file had before it was
   * emptied. */
  if (shrink != 0 || alloc > ntf_le64(key + 0x28)) {
    ntf_st64(key + 0x28, alloc);
  }
  if (shrink != 0 || real > ntf_le64(key + 0x30)) {
    ntf_st64(key + 0x30, real);
  }
  /* This is the copy a directory listing shows, so a change to the file has to
   * move modified / MFT-changed here as well: keeping the record's own times
   * current while the parent's entry still said "created" made the same file
   * report two different dates depending on who looked at it. Creation time is
   * left where it is - this is not a birth. */
  now = ntf_now_filetime();
  if (now != 0u) {
    ntf_st64(key + 0x10, now);
    ntf_st64(key + 0x18, now);
  }
  return 1;
}

/* Patch every entry that names `rec` in one entry list. Same geometry gate as
 * the add/remove paths: a list that cannot be trusted is not patched. */
static int ntf_index_patch_range(ntfs_fs_t *fs, UINT8 *v, UINT32 base,
                                 UINT32 total, UINT32 limit, UINT32 rec,
                                 UINT64 alloc, UINT64 real, int shrink) {
  const char *why = ntf_index_geom(v, base, total, limit);
  UINT32      at = base;
  UINT32      end;
  UINT32      hits = 0u;

  (void)fs;
  if (why != NULL) {
    return ntf_index_write_refuse(why);
  }
  if (rec == 0u) {
    return -1;
  }
  end = (total > limit - base) ? limit : base + total;
  while (at + 0x10u <= end) {
    UINT8 *e = v + at;
    UINT32 elen = ntf_le16(e + 8);

    if ((ntf_le16(e + 12) & NTFS_IDX_LAST) != 0u) {
      break;
    }
    hits += (UINT32)ntf_index_patch_one(e, rec, alloc, real, shrink);
    at += elen;
  }
  if (hits == 0u) {
    static UINT32 reported;

    if (reported < 8u) {
      reported++;
      kputs("[NTFS] size update: record ");
      kputs_hex(rec);
      kputs(" is not in this directory index; sizes left stale\n");
    }
    return -1;
  }
  return 0;
}

/* Record `alloc`/`real` in the parent's index entry for `rec`. Returns 0 when
 * the entry was rewritten, 1 when the tree cannot be patched yet (more than
 * one INDX record: the tree editor is not implemented) or the name is not in
 * it, and -1 on an I/O failure. */
static int ntf_index_set_size_x(ntfs_fs_t *fs, UINT32 dir, UINT32 rec,
                                UINT64 alloc, UINT64 real, int shrink) {
  UINT8        rec_buf[NTFS_RECORD_SIZE];
  UINT32       vlen = 0u;
  const UINT8 *v;
  UINT32       rsize;
  ntfs_attr_t  ia;
  int          have_ia;
  int          rc;

  if (ntfs_record_read(fs, dir, rec_buf) != 0) {
    return -1;
  }
  v = ntf_index_root_value(rec_buf, &vlen);
  if (v == NULL || vlen < 0x30u) {
    return -1;
  }
  rsize = ntf_index_block_size(v, vlen, fs->index_record_size);
  have_ia = (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &ia) == 0 &&
             ia.non_resident && ia.n_runs != 0u);
  kfree(ia.value);
  if (have_ia) {
    UINT32       nrec = ntf_indx_records(fs, dir, rsize);
    ntfs_attr_t  bm;
    int          have_bm;
    UINT8       *blk;
    UINT32       vcn;

    if (nrec == 0u || rsize > NTFS_CLUSTER_SIZE) {
      static UINT32 reported;

      if (reported < 8u) {
        reported++;
        kputs("[NTFS] size update: parent index has ");
        kputs_hex(nrec);
        kputs(" INDX records; sizes left stale\n");
      }
      return 1;
    }
    blk = (UINT8 *)kmalloc(rsize);
    if (blk == NULL) {
      return -1;
    }
    /* The entry for a file lives in exactly one record, and on a directory
     * with more than one the record is not 0: patching record 0 only left
     * every file past the first record reporting its creation size for good.
     * Walk the records that the bitmap marks in use and patch the one that
     * actually names `rec`. */
    have_bm = (ntfs_attr_load(fs, dir, NTFS_AT_BITMAP, &bm) == 0);
    if (ntfs_attr_load(fs, dir, NTFS_AT_INDEX_ALLOC, &ia) != 0 ||
        !ia.non_resident) {
      kfree(ia.value);
      kfree(blk);
      if (have_bm != 0) {
        kfree(bm.value);
      }
      return -1;
    }
    for (vcn = 0u; vcn < nrec; vcn++) {
      UINT8       *h;
      ntf_rec_t    hit;
      int          used = 1;

      if (have_bm != 0) {
        used = ntf_indx_bit(fs, &bm, vcn);
        if (used < 0) {
          rc = -1;
          break;
        }
      }
      if (used == 0) {
        continue;
      }
      if (ntf_indx_record_read(fs, &ia, rsize, vcn, blk) != 0) {
        rc = -1;
        break;
      }
      h = blk + 0x18;
      hit.rec = rec;
      hit.found = 0;
      if (ntf_index_scan(h, ntf_le32(h), ntf_le32(h + 4), rsize - 0x18u,
                         ntf_rec_cb, &hit) < 0) {
        rc = -1;
        break;
      }
      if (hit.found == 0) {
        continue;
      }
      rc = ntf_index_patch_range(fs, h, ntf_le32(h), ntf_le32(h + 4),
                                 rsize - 0x18u, rec, alloc, real, shrink);
      if (rc != 0) {
        /* A damaged list is refused, and has said why: the sizes stay stale
         * but a data write must not fail for it. */
        rc = 1;
        break;
      }
      rc = ntf_indx_write(fs, dir, vcn, blk, rsize);
      rc = (rc == 0) ? 0 : -1;
      break;
    }
    kfree(ia.value);
    kfree(blk);
    if (have_bm != 0) {
      kfree(bm.value);
    }
    if (vcn == nrec) {
      /* The entry is in none of the records: a test-built record, or one that
       * moved out from under us. The sizes stay stale, as before. */
      static UINT32 reported;

      if (reported < 8u) {
        reported++;
        kputs("[NTFS] size update: record ");
        kputs_hex(rec);
        kputs(" is in no index record of its parent; sizes left stale\n");
      }
      return 1;
    }
    return rc;
  }
  {
    UINT32 entries_off = ntf_le32(v + 0x10);

    rc = ntf_index_patch_range(fs, (UINT8 *)v, 0x10u + entries_off,
                               ntf_le32(v + 0x14), vlen, rec, alloc, real,
                               shrink);
  }
  if (rc != 0) {
    return 1;
  }
  return ntfs_record_write(fs, dir, rec_buf);
}

/* Carry the size of the $DATA stream into the two copies that a listing reads:
 * the record's unnamed $FILE_NAME and the parent directory's index entry. Both
 * were left at the creation length, so a file that grew kept reporting its old
 * size to anything that did not open it. Sizes only grow, unless `shrink` is
 * set: emptying a file (ntfs_data_truncate) has to lower them, or `ls` and
 * Windows keep listing the size the file had before it was truncated. */
static int ntf_size_store(ntfs_fs_t *fs, UINT32 rec, UINT64 alloc, UINT64 real,
                          int shrink) {
  UINT8  buf[NTFS_RECORD_SIZE];
  char   name[NTFS_NAME_UTF8_MAX];
  UINT32 off;
  UINT32 alen = 0u;
  UINT32 vlen = 0u;
  UINT32 voff = 0u;
  UINT32 parent;

  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  off = ntf_fn_attr(buf, &alen, &vlen, &voff);
  if (off == 0u) {
    return -1;
  }
  if (alloc == ntf_le64(buf + voff + 0x28) &&
      real == ntf_le64(buf + voff + 0x30)) {
    return 0;
  }
  if (shrink == 0 && alloc <= ntf_le64(buf + voff + 0x28) &&
      real <= ntf_le64(buf + voff + 0x30)) {
    return 0;
  }
  parent = (UINT32)ntf_le64(buf + voff);
  ntf_name_from_u16(buf + voff + 0x42, buf[voff + 0x40], name, sizeof(name));
  if (shrink != 0 || alloc > ntf_le64(buf + voff + 0x28)) {
    ntf_st64(buf + voff + 0x28, alloc);
  }
  if (shrink != 0 || real > ntf_le64(buf + voff + 0x30)) {
    ntf_st64(buf + voff + 0x30, real);
  }
  /* The size changed, which is a modification: move modified / MFT-changed on
   * both copies ($STANDARD_INFORMATION and this record's $FILE_NAME) with it.
   * Windows and every `ls -l` on Linux read these, and they used to stay at
   * whatever the file was created with. */
  ntf_record_stamp(buf, ntf_now_filetime(), 0);
  if (ntfs_record_write(fs, rec, buf) != 0) {
    return -1;
  }
  return ntf_index_set_size_x(fs, parent, rec, alloc, real, shrink);
}

int ntfs_size_sync(ntfs_fs_t *fs, UINT32 rec, UINT64 alloc, UINT64 real) {
  return ntf_size_store(fs, rec, alloc, real, 0);
}

/* The same two copies, this time allowed to move down. Only a truncate asks
 * for it: every other caller writes bytes and can only make a file longer. */
int ntfs_size_set(ntfs_fs_t *fs, UINT32 rec, UINT64 alloc, UINT64 real) {
  return ntf_size_store(fs, rec, alloc, real, 1);
}

/* Is `anc` `dir` itself or one of its ancestors? Walks the same ".." chain
 * lookup uses, capped, so a volume that already holds a loop cannot hang the
 * caller. 1 = inside, 0 = not, -1 = could not tell (also refused). */
static int ntf_dir_inside(ntfs_fs_t *fs, UINT32 dir, UINT32 anc) {
  UINT32 cur = dir;
  UINT32 i;

  for (i = 0u; i < 256u; i++) {
    UINT32 up = 0u;

    if (cur == anc) {
      return 1;
    }
    if (ntf_lookup_rec(fs, cur, "..", &up) != 0) {
      return -1;
    }
    if (up == 0u || up == cur) {
      return 0; /* reached the root (or a record with no parent) */
    }
    cur = up;
  }
  return -1;
}

static int ntf_name_is_dot(const char *name) {
  if (name == NULL || name[0] == '\0') {
    return 1;
  }
  if (name[0] == '.' && name[1] == '\0') {
    return 1;
  }
  return name[0] == '.' && name[1] == '.' && name[2] == '\0';
}

/* Whether two names are byte-for-byte equal. The index collation folds case,
 * so "a.txt" and "A.TXT" compare equal there; a rename that only changes case
 * is still a rename and has to reach the record and the index entry. */
static int ntf_name_exact(const char *a, const char *b) {
  UINT32 i = 0u;

  if (a == NULL || b == NULL) {
    return a == b;
  }
  while (a[i] != '\0' || b[i] != '\0') {
    if (a[i] != b[i]) {
      return 0;
    }
    i++;
  }
  return 1;
}

int ntfs_unlink(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 rec = 0u;
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT16 flags;

  if (ntf_lookup_rec(fs, dir, name, &rec) != 0) {
    return -1;
  }
  if (rec == 0u || rec == fs->root_record || rec < NTFS_FIRST_USER_RECORD) {
    return -1;
  }
  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  flags = ntf_le16(buf + 0x16);
  if ((flags & NTFS_REC_DIR) != 0u) {
    UINT32 kids = 0u;

    if (ntf_dir_is_empty(fs, rec, &kids) != 0 || kids != 0u) {
      kputs("[NTFS] unlink: directory is not empty\n");
      return -1;
    }
  }
  /* Ask before removing the name: a record whose runlist cannot be decoded
   * used to lose its name and then free whatever the broken offsets named. */
  if (ntf_record_release(fs, rec, 0) != 0) {
    kputs("[NTFS] unlink: record runs cannot be decoded; refused\n");
    return -1;
  }
  if (ntf_index_remove(fs, dir, name) != 0) {
    return -1;
  }
  ntf_dir_stamp(fs, dir);
  return ntfs_record_free(fs, rec);
}

/* Moving a directory has to move three things: the name entry in the old
 * parent, the name entry in the new parent, and the moved record's own
 * $FILE_NAME (which names its parent and is what ".." reads), plus the ".."
 * entry inside the moved directory. The name entry alone is what this used to
 * move, so after a cross-parent rename ".." went back to the old parent, and
 * a directory could be moved under one of its own children, building a loop
 * that no later lookup climbing ".." could ever leave. */
int ntfs_rename(ntfs_fs_t *fs, UINT32 olddir, const char *oldname,
                UINT32 newdir, const char *newname) {
  UINT32 rec = 0u;
  UINT32 clash = 0u;
  UINT32 off;
  UINT32 voff = 0u;
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT16 flags;
  UINT8  is_dir;
  UINT64 size = 0u;

  if (ntf_name_is_dot(oldname) || ntf_name_is_dot(newname)) {
    kputs("[NTFS] rename: \".\" and \"..\" cannot be renamed\n");
    return -1;
  }
  if (!ntf_name_fits(newname)) {
    return -1;
  }
  if (ntf_lookup_rec(fs, olddir, oldname, &rec) != 0 || rec == 0u) {
    return -1;
  }
  /* Comparing with the index collation alone made "a.txt" -> "A.TXT" look
   * like the name it already has, so the rename returned success and the
   * stored name kept its old case forever. */
  if (olddir == newdir && ntf_name_exact(oldname, newname)) {
    return 0; /* already there: no index or record write */
  }
  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  flags = ntf_le16(buf + 0x16);
  is_dir = (UINT8)((flags & NTFS_REC_DIR) ? 1u : 0u);
  off = ntf_fn_attr(buf, NULL, NULL, &voff);
  if (off != 0u) {
    size = ntf_le64(buf + voff + 0x28);
  }

  if (is_dir) {
    if (newdir == rec || ntf_dir_inside(fs, newdir, rec) != 0) {
      kputs("[NTFS] rename: cannot move a directory into itself\n");
      return -1;
    }
  }

  /* POSIX rename replaces an existing target. An NTFS index holds one entry
   * per name, so the target has to go before the new entry can be added: the
   * kinds must match (a file does not replace a directory and the reverse),
   * and a directory target has to be empty (ntfs_unlink refuses otherwise). */
  if (ntf_lookup_rec(fs, newdir, newname, &clash) != 0) {
    return -1;
  }
  if (clash == rec) {
    clash = 0u; /* case-only change: this is the source's own entry */
  }
  if (clash != 0u) {
    UINT8  cbuf[NTFS_RECORD_SIZE];
    UINT16 cflags;

    if (ntfs_record_read(fs, clash, cbuf) != 0) {
      return -1;
    }
    cflags = ntf_le16(cbuf + 0x16);
    if ((UINT8)((cflags & NTFS_REC_DIR) ? 1u : 0u) != is_dir) {
      kputs("[NTFS] rename: cannot replace an entry of the other type\n");
      return -1;
    }
  }

  if (ntf_record_rekey(fs, rec, newdir, newname) != 0) {
    kputs("[NTFS] rename: cannot rewrite the record's FILE_NAME\n");
    return -1;
  }
  if (ntf_index_remove(fs, olddir, oldname) != 0) {
    (void)ntf_record_rekey(fs, rec, olddir, oldname);
    return -1;
  }
  if (clash != 0u && ntfs_unlink(fs, newdir, newname) != 0) {
    (void)ntf_record_rekey(fs, rec, olddir, oldname);
    (void)ntf_index_add(fs, olddir, rec, oldname, is_dir, size);
    kputs("[NTFS] rename: cannot remove the entry being replaced\n");
    return -1;
  }
  if (ntf_index_add(fs, newdir, rec, newname, is_dir, size) != 0) {
    (void)ntf_record_rekey(fs, rec, olddir, oldname);
    (void)ntf_index_add(fs, olddir, rec, oldname, is_dir, size);
    return -1;
  }
  /* The moved directory's own ".." entry still names the old parent. */
  if (is_dir && olddir != newdir) {
    if (ntf_index_remove(fs, rec, "..") != 0 ||
        ntf_index_add(fs, rec, newdir, "..", 1u, 0u) != 0) {
      (void)ntf_index_remove(fs, newdir, newname);
      (void)ntf_index_add(fs, olddir, rec, oldname, is_dir, size);
      (void)ntf_record_rekey(fs, rec, olddir, oldname);
      kputs("[NTFS] rename: cannot repoint the moved directory's \"..\"\n");
      return -1;
    }
  }
  /* A rename changes the name list of both directories, so both show it. */
  ntf_dir_stamp(fs, olddir);
  if (newdir != olddir) {
    ntf_dir_stamp(fs, newdir);
  }
  return 0;
}

/* ---- record allocation ----------------------------------------------- */

int ntfs_record_alloc(ntfs_fs_t *fs, UINT32 *rec_out) {
  UINT32 rec;
  UINT32 count = (UINT32)(fs->mft_bytes / fs->mft_record_size);

  if (rec_out == NULL) {
    return -1;
  }
  for (rec = NTFS_FIRST_USER_RECORD; rec < count; rec++) {
    UINT8 buf[NTFS_RECORD_SIZE];
    if (ntfs_record_read(fs, rec, buf) == 0 &&
        (ntf_le16(buf + 0x16) & NTFS_REC_IN_USE) == 0u) {
      *rec_out = rec;
      return 0;
    }
  }
  return -1;
}

/* Walk one non-resident attribute's runlist and, when `free_it` is set, hand
 * every run back to the bitmap.
 *
 * The on-disk encoding is a chain of (length, relative-LCN) pairs: each field
 * is as wide as its own header nibble says, and the LCN is a delta from the
 * previous run. The old release path read the offset field as an absolute LCN
 * *with the length's width* and stopped after the first pair. A file whose
 * first run sat past cluster 255 therefore freed whatever cluster the low
 * byte of the offset named - often the MFT - while its real clusters stayed
 * marked in use, and a fragmented file leaked every run past the first.
 *
 * `free_it == 0` only validates, so the caller can refuse a record whose runs
 * it cannot decode before the name is removed. */
static int ntf_runlist_walk(ntfs_fs_t *fs, const UINT8 *a, int free_it) {
  UINT32 end;
  UINT32 at;
  UINT32 seen = 0u;

  if (fs == NULL || a == NULL) {
    return -1;
  }
  if (a[8] == 0u) {
    return 0; /* resident: nothing on disk belongs to it */
  }
  end = ntf_le32(a + 4);
  if (end < NTFS_ATTR_HDR || end > NTFS_RECORD_SIZE) {
    return -1;
  }
  at = ntf_le16(a + 0x20);
  if (at < NTFS_ATTR_HDR || at >= end) {
    return -1;
  }
  {
    UINT64 lcn = 0u;

    while (at < end) {
      UINT8  hdr = a[at++];
      UINT32 lb;
      UINT32 ob;
      UINT64 count = 0u;
      INT64  delta = 0;
      UINT32 i;

      if (hdr == 0u) {
        break; /* runlist terminator */
      }
      lb = hdr & 0x0Fu;
      ob = (hdr >> 4) & 0x0Fu;
      if (lb == 0u || lb > 8u || ob > 8u || at + lb + ob > end) {
        return -1;
      }
      for (i = 0u; i < lb; i++) {
        count |= (UINT64)a[at++] << (8u * i);
      }
      for (i = 0u; i < ob; i++) {
        delta |= (INT64)(UINT64)a[at++] << (8u * i);
      }
      if (ob == 8u && delta < 0) {
        return -1; /* negation below would overflow */
      }
      if (ob != 0u && ob < 8u && (delta & ((INT64)1 << (ob * 8u - 1u))) != 0) {
        delta |= -(INT64)((UINT64)1 << (ob * 8u));
      }
      if (count == 0u || count > fs->cluster_count) {
        return -1;
      }
      seen++;
      if (ob == 0u) {
        continue; /* sparse run: owns no clusters */
      }
      if (delta < 0 && (UINT64)(-delta) > lcn) {
        return -1;
      }
      lcn = (UINT64)((INT64)lcn + delta);
      if (lcn >= fs->cluster_count || count > fs->cluster_count - lcn) {
        return -1;
      }
      if (free_it != 0 && ntf_cluster_free(fs, lcn, count) != 0) {
        return -1;
      }
    }
  }
  return seen == 0u ? -1 : 0;
}

/* Every non-resident $DATA / $INDEX_ALLOCATION attribute of one record, in
 * both passes: validate all of them first, release only when the whole record
 * decoded. A record refused here keeps its clusters and stays in use. */
static int ntf_record_release(ntfs_fs_t *fs, UINT32 rec, int free_it) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT32 off;
  UINT32 used;

  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  off = ntf_rec_attr_off(buf);
  used = ntf_le32(buf + 0x18);
  if (used < NTFS_ATTR_HDR || used > NTFS_RECORD_SIZE) {
    return -1;
  }
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + off);
    UINT32 len = ntf_le32(buf + off + 4);

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR || off + len > used) {
      break;
    }
    if ((t == NTFS_AT_DATA || t == NTFS_AT_INDEX_ALLOC) &&
        buf[off + 8] != 0u && buf[off + 9] == 0u) {
      if (ntf_runlist_walk(fs, buf + off, free_it) != 0) {
        return -1;
      }
    }
    off += len;
  }
  return 0;
}

int ntfs_record_free(ntfs_fs_t *fs, UINT32 rec) {
  UINT8 buf[NTFS_RECORD_SIZE];

  if (rec < NTFS_FIRST_USER_RECORD || ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  if (ntf_record_release(fs, rec, 0) != 0) {
    kputs("[NTFS] record runs cannot be decoded; release refused\n");
    return -1;
  }
  /* Mark the record free on the medium *before* handing its clusters back.
   * The old order released the clusters first and cleared the in-use flag
   * last: when that final record write failed, the volume kept an in-use
   * MFT record whose $DATA still named clusters the bitmap had already handed
   * out, so the next allocation could overwrite the blocks the record points
   * at (one cluster owned twice). With the flag write as the commit point, a
   * failure there leaves the record and its clusters exactly as they were; a
   * failure while releasing clusters afterwards can only leak them behind a
   * record that is already free. */
  ntf_st16(buf + 0x16, 0u);
  if (ntfs_record_write(fs, rec, buf) != 0) {
    return -1;
  }
  if (ntf_record_release(fs, rec, 1) != 0) {
    kputs("[NTFS] record free: cluster release incomplete\n");
    return -1;
  }
  return 0;
}



