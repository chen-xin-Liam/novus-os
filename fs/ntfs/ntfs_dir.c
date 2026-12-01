/**
 * Novus OS - NTFS directories, records and formatting.
 *
 * Directory indexes are kept resident in the INDEX_ROOT attribute. That is
 * enough for the standard Novus tree (a few dozen names per directory) and
 * avoids the INDX allocation path on the write side. Reading a foreign NTFS
 * volume with INDEX_ALLOCATION is not supported yet; the mount logs it.
 */

#include "kernel.h"
#include "heap.h"
#include "blkdev.h"
#include "ntfs.h"
#include "ntfs_int.h"

#define NTF_IDX_ROOT_SPACE (NTFS_RECORD_SIZE - 0x80u)

static UINT32 ntf_strlen(const char *s) {
  UINT32 n = 0u;
  while (s != NULL && s[n] != '\0') {
    n++;
  }
  return n;
}

static int ntf_strcmp(const char *a, const char *b) {
  UINT32 i = 0u;
  if (a == NULL || b == NULL) {
    return (a == b) ? 0 : 1;
  }
  while (a[i] != '\0' && b[i] != '\0') {
    if ((UINT8)a[i] != (UINT8)b[i]) {
      return (int)(UINT8)a[i] - (int)(UINT8)b[i];
    }
    i++;
  }
  return (int)(UINT8)a[i] - (int)(UINT8)b[i];
}

static void ntf_name_to_u16(const char *name, UINT8 *out, UINT32 *len_out,
                            UINT32 cap) {
  UINT32 i = 0u;

  while (name[i] != '\0' && i + 1u < cap / 2u) {
    out[i * 2u] = (UINT8)name[i];
    out[i * 2u + 1u] = 0u;
    i++;
  }
  *len_out = i;
}

static void ntf_name_from_u16(const UINT8 *src, UINT32 len, char *out,
                              UINT32 cap) {
  UINT32 i;

  if (cap == 0u) {
    return;
  }
  for (i = 0u; i < len && i + 1u < cap; i++) {
    UINT16 c = ntf_le16(src + i * 2u);
    out[i] = (c < 0x80u) ? (char)c : '?';
  }
  out[i] = '\0';
}

static UINT32 ntf_align8(UINT32 v) { return (v + 7u) & ~7u; }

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

int ntf_index_walk(ntfs_fs_t *fs, UINT32 dir, ntf_index_cb_t cb, void *arg) {
  UINT8        rec[NTFS_RECORD_SIZE];
  UINT32       vlen = 0u;
  const UINT8 *v;
  UINT32       entries_off;
  UINT32       total;
  UINT32       at;

  if (cb == NULL || ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  v = ntf_index_root_value(rec, &vlen);
  if (v == NULL || vlen < 0x30u) {
    return -1;
  }
  if ((v[0x10 + 0x0Cu] & 1u) != 0u) {
    kputs("[NTFS] index allocation present, unsupported\n");
  }
  entries_off = ntf_le32(v + 0x10);
  total = ntf_le32(v + 0x14);
  at = 0x10u + entries_off;
  while (at + 0x10u <= vlen && at + 0x10u <= 0x10u + total) {
    const UINT8 *e = v + at;
    UINT32 elen = ntf_le16(e + 8);
    UINT16 flags = ntf_le16(e + 12);
    UINT64 ref = ntf_le64(e);
    UINT32 recno = ntf_record_from_ref(ref);
    const UINT8 *key = e + 0x10;
    UINT32 keylen = ntf_le16(e + 10);
    char    name[NTFS_NAME_MAX + 1];
    UINT32  nl;
    UINT8   is_dir;
    UINT64  size;

    if (elen < 0x10u) {
      break;
    }
    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    if (keylen >= 0x42u && 0x42u + (UINT32)key[0x40] * 2u <= keylen) {
      nl = key[0x40];
      ntf_name_from_u16(key + 0x42, nl, name, sizeof(name));
      is_dir = ((ntf_le32(key + 0x38) & 0x10u) != 0u) ? 1u : 0u;
      size = ntf_le64(key + 0x30);
      if (cb(arg, recno, name, is_dir, size) != 0) {
        return 0;
      }
    }
    at += elen;
  }
  return 0;
}

typedef struct {
  const char *want;
  UINT32      found;
} ntf_find_ctx_t;

static int ntf_find_cb(void *arg, UINT32 rec, const char *name, UINT8 is_dir,
                       UINT64 size) {
  ntf_find_ctx_t *c = (ntf_find_ctx_t *)arg;
  (void)is_dir;
  (void)size;
  if (ntf_strcmp(c->want, name) == 0) {
    c->found = rec;
    return 1;
  }
  return 0;
}

UINT32 ntfs_lookup(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  ntf_find_ctx_t c;

  if (name == NULL) {
    return 0u;
  }
  if (ntf_strcmp(name, ".") == 0) {
    return dir;
  }
  if (ntf_strcmp(name, "..") == 0) {
    UINT8 rec[NTFS_RECORD_SIZE];
    if (ntfs_record_read(fs, dir, rec) != 0) {
      return 0u;
    }
    /* The FILE_NAME attribute of the directory names its parent. */
    {
      UINT32 off = ntf_rec_attr_off(rec);
      UINT32 used = ntf_le32(rec + 0x18);
      while (off + NTFS_ATTR_HDR <= used) {
        UINT32 t = ntf_le32(rec + off);
        UINT32 len = ntf_le32(rec + off + 4);
        if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
          break;
        }
        if (t == NTFS_AT_FILE_NAME && rec[off + 9] == 0u) {
          const UINT8 *v = rec + off + ntf_le16(rec + off + 0x14);
          return (UINT32)ntf_le64(v) & 0xFFFFFFFFu;
        }
        off += len;
      }
    }
    return 0u;
  }
  c.want = name;
  c.found = 0u;
  (void)ntf_index_walk(fs, dir, ntf_find_cb, &c);
  return c.found;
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
  v[0x40] = (UINT8)(ntf_strlen(name) > NTFS_NAME_MAX ? NTFS_NAME_MAX
                                                 : ntf_strlen(name));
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

  /* STANDARD_INFORMATION. */
  memset(v, 0, 48u);
  ntf_st32(v, 0x20u); /* FILE_ATTRIBUTE_ARCHIVE */
  off += ntf_put_attr_resident(rec, off, NTFS_AT_STANDARD_INFO, id++, v, 48u);

  /* FILE_NAME. */
  memset(v, 0, sizeof(v));
  vlen = ntf_filename_value(v, parent, name, is_dir, size, 1u);
  off += ntf_put_attr_resident(rec, off, NTFS_AT_FILE_NAME, id++, v, vlen);

  if (!is_dir) {
    if (data_len <= 700u) {
      /* Reserve room so the first write can grow the resident value in
       * place without rebuilding the attribute list. */
      off += ntf_put_attr_resident_cap(rec, off, NTFS_AT_DATA, id++, data,
                                       data_len, 700u);
    } else {
      UINT64 clusters = (data_len + fs->cluster_size - 1u) / fs->cluster_size;
      UINT64 lcn = 0u;
      if (ntf_cluster_alloc(fs, clusters, &lcn) != 0 ||
          ntf_write_clusters(fs, lcn, clusters, data) != 0) {
        return -1;
      }
      off += ntf_put_attr_nonres(rec, off, NTFS_AT_DATA, id++, lcn, clusters,
                                 data_len, clusters * fs->cluster_size);
    }
  } else {
    /* Empty INDEX_ROOT: header plus one last entry. */
    memset(v, 0, sizeof(v));
    ntf_st32(v, NTFS_AT_FILE_NAME);
    ntf_st32(v + 4, 1u);
    ntf_st32(v + 8, fs->index_record_size);
    v[0x0C] = 1u;
    ntf_st32(v + 0x10, 0x10u); /* entries offset */
    ntf_st32(v + 0x14, 0x20u); /* total entries size */
    ntf_st32(v + 0x18, fs->index_record_size - 0x18u);
    v[0x1C] = 0u;
    /* last entry at v+0x20 */
    ntf_st16(v + 0x20 + 8u, 0x10u);
    ntf_st16(v + 0x20 + 12u, NTFS_IDX_LAST);
    off += ntf_put_attr_resident(rec, off, NTFS_AT_INDEX_ROOT, id++, v,
                                 0x30u);
  }

  /* End marker. */
  ntf_st32(rec + off, NTFS_AT_END);
  ntf_st32(rec + off + 4, 0u);
  off += 8u;
  ntf_st32(rec + 0x18, off);
  return ntfs_record_write(fs, recno, rec);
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

  if (ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  v = ntf_index_root_value(rec, &vlen);
  if (v == NULL || vlen < 0x30u) {
    return -1;
  }
  entries_off = ntf_le32(v + 0x10);
  total = ntf_le32(v + 0x14);
  memcpy(nv, v, 0x10u + entries_off);
  nvlen = 0x10u + entries_off;
  at = 0x10u + entries_off;

  while (at + 0x10u <= 0x10u + total && at + 0x10u <= vlen) {
    const UINT8 *e = v + at;
    UINT32 elen = ntf_le16(e + 8);
    UINT16 flags = ntf_le16(e + 12);
    const UINT8 *key = e + 0x10;
    UINT32 keylen = ntf_le16(e + 10);
    char    name[NTFS_NAME_MAX + 1];
    int     drop = 0;

    if (elen < 0x10u) {
      break;
    }
    if ((flags & NTFS_IDX_LAST) != 0u) {
      break;
    }
    name[0] = '\0';
    if (remove_name != NULL && keylen >= 0x42u) {
      ntf_name_from_u16(key + 0x42, key[0x40], name, sizeof(name));
      if (ntf_strcmp(name, remove_name) == 0) {
        drop = 1;
      }
    }
    if (!drop) {
      if (nvlen + elen > sizeof(nv) - 0x30u) {
        return -1;
      }
      memcpy(nv + nvlen, e, elen);
      nvlen += elen;
    }
    at += elen;
  }

  if (add_name != NULL) {
    UINT32 nlen = (UINT32)ntf_strlen(add_name);
    UINT32 keylen = 0x42u + nlen * 2u;
    UINT32 elen = ntf_align8(0x10u + keylen);
    UINT8 *e;
    UINT8  key[0x42u + NTFS_NAME_MAX * 2u];

    if (nvlen + elen + 0x10u > sizeof(nv)) {
      return -1;
    }
    e = nv + nvlen;
    memset(e, 0, elen);
    ntf_st64(e, ntf_ref_make(add_rec, 1u));
    ntf_st16(e + 8, (UINT16)elen);
    ntf_st16(e + 10, (UINT16)keylen);
    ntf_st16(e + 12, 0u);
    memset(key, 0, sizeof(key));
    (void)ntf_filename_value(key, dir, add_name, add_dir, add_size, 1u);
    memcpy(e + 0x10, key, keylen);
    nvlen += elen;
  }

  /* Last entry. */
  {
    UINT8 *e = nv + nvlen;
    memset(e, 0, 0x10u);
    ntf_st16(e + 8, 0x10u);
    ntf_st16(e + 12, NTFS_IDX_LAST);
    nvlen += 0x10u;
  }
  ntf_st32(nv + 0x14, nvlen - 0x10u);
  ntf_st32(nv + 0x18, fs->index_record_size - 0x18u);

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

static UINT32 ntf_new_record(ntfs_fs_t *fs, UINT32 dir, const char *name,
                             UINT8 is_dir) {
  UINT32 rec = 0u;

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
  /* A new directory needs its own "." and ".." entries. */
  if (is_dir) {
    (void)ntf_index_add(fs, rec, rec, ".", 1u, 0u);
    (void)ntf_index_add(fs, rec, dir, "..", 1u, 0u);
  }
  return rec;
}

UINT32 ntfs_creat(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  if (name == NULL || name[0] == '\0') {
    return 0u;
  }
  if (ntfs_lookup(fs, dir, name) != 0u) {
    return 0u;
  }
  return ntf_new_record(fs, dir, name, 0u);
}

UINT32 ntfs_create_with_data(ntfs_fs_t *fs, UINT32 dir, const char *name,
                             const UINT8 *data, UINT32 len) {
  UINT32 rec = 0u;

  if (name == NULL || name[0] == '\0' || ntfs_lookup(fs, dir, name) != 0u) {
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
  return rec;
}

UINT32 ntfs_mkdir(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  if (name == NULL || name[0] == '\0') {
    return 0u;
  }
  if (ntfs_lookup(fs, dir, name) != 0u) {
    return 0u;
  }
  return ntf_new_record(fs, dir, name, 1u);
}

int ntfs_unlink(ntfs_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 rec = ntfs_lookup(fs, dir, name);

  if (rec == 0u || rec == fs->root_record || rec < NTFS_FIRST_USER_RECORD) {
    return -1;
  }
  if (ntf_index_remove(fs, dir, name) != 0) {
    return -1;
  }
  return ntfs_record_free(fs, rec);
}

int ntfs_rename(ntfs_fs_t *fs, UINT32 olddir, const char *oldname,
                UINT32 newdir, const char *newname) {
  UINT32 rec = ntfs_lookup(fs, olddir, oldname);
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT16 flags;

  if (rec == 0u || ntfs_lookup(fs, newdir, newname) != 0u) {
    return -1;
  }
  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  flags = ntf_le16(buf + 0x16);
  if (ntf_index_remove(fs, olddir, oldname) != 0) {
    return -1;
  }
  if (ntf_index_add(fs, newdir, rec, newname, (flags & NTFS_REC_DIR) ? 1u : 0u,
                    0u) != 0) {
    (void)ntf_index_add(fs, olddir, rec, oldname,
                        (flags & NTFS_REC_DIR) ? 1u : 0u, 0u);
    return -1;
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

int ntfs_record_free(ntfs_fs_t *fs, UINT32 rec) {
  UINT8 buf[NTFS_RECORD_SIZE];
  UINT32 off;
  UINT32 used;

  if (rec < NTFS_FIRST_USER_RECORD || ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  off = ntf_rec_attr_off(buf);
  used = ntf_le32(buf + 0x18);
  while (off + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(buf + off);
    UINT32 len = ntf_le32(buf + off + 4);
    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_DATA && buf[off + 8] != 0u) {
      UINT64 lcn = 0u;
      UINT64 clusters = 0u;
      const UINT8 *rl = buf + off + ntf_le16(buf + off + 0x20);
      if (rl[0] != 0u) {
        UINT32 lb = rl[0] & 0x0Fu;
        UINT32 i;
        if (lb >= 1u) {
          clusters = rl[1];
        }
        for (i = 1u; i < lb; i++) {
          clusters |= (UINT64)rl[1 + i] << (8u * i);
        }
        if ((rl[0] >> 4) != 0u) {
          lcn = rl[1 + lb];
        }
      }
      if (clusters != 0u) {
        (void)ntf_cluster_free(fs, lcn, clusters);
      }
    }
    off += len;
  }
  ntf_st16(buf + 0x16, 0u);
  return ntfs_record_write(fs, rec, buf);
}
