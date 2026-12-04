/**
 * Novus OS - NTFS formatter.
 *
 * Creates the smallest volume the driver (and ntfsls/Windows) can mount:
 * 4 KiB clusters, 1 KiB MFT records, the mandatory system records, a
 * resident root index and a $Bitmap. No compression, quotas or reparse
 * points are produced.
 */

#include "kernel.h"
#include "heap.h"
#include "blkdev.h"
#include "ntfs.h"
#include "ntfs_int.h"

#define FMT_MFT_LCN      1u
#define FMT_MFT_RECORDS  1024u
#define FMT_MFT_CLUSTERS 256u
#define FMT_MIRROR_LCN   257u
#define FMT_MIRROR_CLUSTERS 4u
#define FMT_MFT_BITMAP_LCN 261u
#define FMT_BITMAP_LCN   262u
#define FMT_UPCASE_CLUSTERS 32u

static void fmt_rec_init(UINT8 *rec, UINT32 recno, UINT16 flags) {
  memset(rec, 0, NTFS_RECORD_SIZE);
  memcpy(rec, "FILE", 4);
  ntf_st16(rec + 4, NTFS_USA_OFF);
  ntf_st16(rec + 6, 3u);
  ntf_st16(rec + 0x10, 1u);
  ntf_st16(rec + 0x12, 1u);
  ntf_st16(rec + 0x14, 0x38u);
  ntf_st16(rec + 0x16, flags);
  ntf_st32(rec + 0x1C, NTFS_RECORD_SIZE);
  ntf_st16(rec + 0x28, 8u);
  ntf_st32(rec + 0x2C, recno);
}

static UINT32 fmt_put_res(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                          const UINT8 *v, UINT32 vlen) {
  UINT8 *a = rec + off;
  UINT32 total = (NTFS_ATTR_HDR + vlen + 7u) & ~7u;

  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  ntf_st16(a + 0x0E, id);
  ntf_st32(a + 0x10, vlen);
  ntf_st16(a + 0x14, NTFS_ATTR_HDR);
  if (vlen != 0u && v != NULL) {
    memcpy(a + NTFS_ATTR_HDR, v, vlen);
  }
  return total;
}

static UINT32 fmt_put_nonres(UINT8 *rec, UINT32 off, UINT32 type, UINT16 id,
                             UINT64 lcn, UINT64 clusters, UINT64 data_size,
                             UINT64 alloc_size) {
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
  total = (0x40u + 1u + lb + ob + 1u + 7u) & ~7u;
  memset(a, 0, total);
  ntf_st32(a, type);
  ntf_st32(a + 4, total);
  a[8] = 1u;
  ntf_st16(a + 0x0E, id);
  ntf_st64(a + 0x10, 0u);
  ntf_st64(a + 0x18, clusters - 1u);
  ntf_st16(a + 0x20, 0x40u);
  ntf_st64(a + 0x28, alloc_size);
  ntf_st64(a + 0x30, data_size);
  ntf_st64(a + 0x38, data_size);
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

static UINT32 fmt_filename(UINT8 *v, UINT32 parent, const char *name,
                           UINT8 is_dir, UINT64 size) {
  UINT32 n = 0u;

  memset(v, 0, 0x42u + NTFS_NAME_MAX * 2u);
  ntf_st64(v, (UINT64)parent);
  ntf_st64(v + 0x28, size);
  ntf_st64(v + 0x30, size);
  ntf_st32(v + 0x38, is_dir ? 0x10u : 0x20u);
  /* UTF-16LE, so a CJK name survives the round trip through the reader. */
  ntf_name_to_u16(name, v + 0x42u, &n, NTFS_NAME_MAX * 2u);
  if (n > NTFS_NAME_MAX) {
    n = NTFS_NAME_MAX;
  }
  v[0x40] = (UINT8)n;
  v[0x41] = 1u;
  return 0x42u + n * 2u;
}

/* Root INDEX_ROOT for a directory whose entries live in INDX block 0. */
static UINT32 fmt_empty_index_alloc(UINT8 *v, UINT32 block_size) {
  memset(v, 0, 0x38u);
  ntf_st32(v, NTFS_AT_FILE_NAME);
  ntf_st32(v + 4, 1u);
  ntf_st32(v + 8, block_size);
  v[0x0C] = 1u;
  ntf_st32(v + 0x10, 0x10u);
  ntf_st32(v + 0x14, 0x28u);
  ntf_st32(v + 0x18, 0x28u);
  v[0x1C] = 1u;
  ntf_st16(v + 0x20 + 8u, 0x18u);
  ntf_st16(v + 0x20 + 12u, NTFS_IDX_HAS_CHILD | NTFS_IDX_LAST);
  ntf_st64(v + 0x30, 0u);
  return 0x38u;
}

static void fmt_indx_init(UINT8 *buf, UINT32 size) {
  memset(buf, 0, size);
  memcpy(buf, "INDX", 4);
  ntf_st16(buf + 4, 0x28u);
  ntf_st16(buf + 6, (UINT16)(size / NTFS_SECTOR_SIZE + 1u));
  ntf_st32(buf + 0x18, 0x28u);
  ntf_st32(buf + 0x1C, 0x38u);
  ntf_st32(buf + 0x20, size - 0x18u);
  ntf_st16(buf + 0x40 + 8u, 0x10u);
  ntf_st16(buf + 0x40 + 12u, NTFS_IDX_LAST);
}

static void fmt_indx_fixup(UINT8 *buf, UINT32 size) {
  UINT16 uo = ntf_le16(buf + 4);
  UINT16 uc = ntf_le16(buf + 6);
  UINT16 usn = 1u;
  UINT32 i;

  ntf_st16(buf + uo, usn);
  for (i = 1u; i < uc; i++) {
    UINT32 at = i * NTFS_SECTOR_SIZE;
    if (at > size) {
      break;
    }
    ntf_st16(buf + uo + 2u * i, ntf_le16(buf + at - 2u));
    ntf_st16(buf + at - 2u, usn);
  }
}

static UINT32 fmt_finish(UINT8 *rec, UINT32 off) {
  ntf_st32(rec + off, NTFS_AT_END);
  ntf_st32(rec + off + 4, 0u);
  off += 8u;
  ntf_st32(rec + 0x18, off);
  return off;
}

/* Enough of the Unicode uppercase table for the names Novus writes. ntfs-3g
 * validates the $UpCase file, so a pure identity table is rejected even
 * though it is monotonic. */
static UINT16 fmt_upcase(UINT16 c) {
  if (c >= 'a' && c <= 'z') {
    return (UINT16)(c - 0x20u);
  }
  if (c >= 0xE0u && c <= 0xFEu && c != 0xF7u) {
    return (UINT16)(c - 0x20u);
  }
  if (c == 0xFFu) {
    return 0x178u;
  }
  if (c >= 0x3B1u && c <= 0x3C9u) {
    return c == 0x3C2u ? 0x3A3u : (UINT16)(c - 0x20u);
  }
  if (c >= 0x430u && c <= 0x44Fu) {
    return (UINT16)(c - 0x20u);
  }
  if (c >= 0x450u && c <= 0x45Fu) {
    return (UINT16)(c - 0x50u);
  }
  return c;
}

int ntfs_format(ntfs_fs_t *fs, blkdev_t *dev, UINT64 bytes) {
  UINT64 cluster_count;
  UINT64 bitmap_bytes;
  UINT64 bitmap_clusters;
  UINT64 upcase_lcn;
  UINT64 attrdef_lcn;
  UINT64 root_idx_lcn;
  UINT64 extend_idx_lcn;
  UINT64 data_lcn;
  UINT8 *mft;
  UINT8 *zero;
  UINT8 *bmp;
  UINT8 *mftbmp;
  UINT8 *upcase;
  UINT8 *attrdef;
  UINT8 *rec;
  UINT8  val[8192];
  UINT32 off;
  UINT32 id;
  UINT32 i;
  UINT64 lcn;

  if (fs == NULL || dev == NULL || bytes < 8u * NTFS_CLUSTER_SIZE) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->bytes_per_sector = NTFS_SECTOR_SIZE;
  fs->sectors_per_cluster = NTFS_CLUSTER_SIZE / NTFS_SECTOR_SIZE;
  fs->cluster_size = NTFS_CLUSTER_SIZE;
  fs->mft_record_size = NTFS_RECORD_SIZE;
  fs->index_record_size = NTFS_CLUSTER_SIZE;
  cluster_count = bytes / NTFS_CLUSTER_SIZE;
  bitmap_bytes = (cluster_count + 7u) / 8u;
  bitmap_clusters = (bitmap_bytes + NTFS_CLUSTER_SIZE - 1u) / NTFS_CLUSTER_SIZE;
  upcase_lcn = FMT_BITMAP_LCN + bitmap_clusters;
  attrdef_lcn = upcase_lcn + FMT_UPCASE_CLUSTERS;
  root_idx_lcn = attrdef_lcn + 1u;
  extend_idx_lcn = root_idx_lcn + 1u;
  data_lcn = extend_idx_lcn + 1u;
  if (cluster_count < data_lcn + 8u) {
    return -1;
  }

  mft = (UINT8 *)kmalloc(FMT_MFT_RECORDS * NTFS_RECORD_SIZE);
  zero = (UINT8 *)kmalloc(NTFS_CLUSTER_SIZE);
  bmp = (UINT8 *)kmalloc(bitmap_clusters * NTFS_CLUSTER_SIZE);
  mftbmp = (UINT8 *)kmalloc(NTFS_CLUSTER_SIZE);
  upcase = (UINT8 *)kmalloc(FMT_UPCASE_CLUSTERS * NTFS_CLUSTER_SIZE);
  attrdef = (UINT8 *)kmalloc(NTFS_CLUSTER_SIZE);
  if (mft == NULL || zero == NULL || bmp == NULL || mftbmp == NULL ||
      upcase == NULL || attrdef == NULL) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }
  memset(mft, 0, FMT_MFT_RECORDS * NTFS_RECORD_SIZE);
  memset(zero, 0, NTFS_CLUSTER_SIZE);

  /* MFT allocation bitmap: records 0..11 are the system files. */
  memset(mftbmp, 0, NTFS_CLUSTER_SIZE);
  for (i = 0u; i < 12u; i++) {
    mftbmp[i / 8u] = (UINT8)(mftbmp[i / 8u] | (1u << (i % 8u)));
  }
  /* $UpCase: codepoint -> uppercase mapping. */
  for (i = 0u; i < 65536u; i++) {
    ntf_st16(upcase + i * 2u, fmt_upcase((UINT16)i));
  }
  /* $AttrDef: the definitions of the attributes this volume actually uses. */
  memset(attrdef, 0, NTFS_CLUSTER_SIZE);
  {
    static const struct {
      const char *name;
      UINT32 type;
      UINT32 collation;
    } defs[] = {
        { "$STANDARD_INFORMATION", NTFS_AT_STANDARD_INFO, 0u },
        { "$FILE_NAME", NTFS_AT_FILE_NAME, 1u },
        { "$DATA", NTFS_AT_DATA, 0u },
        { "$INDEX_ROOT", NTFS_AT_INDEX_ROOT, 1u },
        { "$INDEX_ALLOCATION", NTFS_AT_INDEX_ALLOC, 1u },
        { "$BITMAP", NTFS_AT_BITMAP, 0u },
    };
    UINT32 d;
    for (d = 0u; d < 6u; d++) {
      UINT8 *e = attrdef + d * 0xA0u;
      UINT32 k;
      for (k = 0u; defs[d].name[k] != '\0' && k < 63u; k++) {
        e[k * 2u] = (UINT8)defs[d].name[k];
      }
      ntf_st32(e + 0x80, defs[d].type);
      ntf_st32(e + 0x84, 0u);
      ntf_st32(e + 0x88, defs[d].collation);
      ntf_st32(e + 0x8C, 0u);
      ntf_st64(e + 0x90, 0u);
      ntf_st64(e + 0x98, 0xFFFFFFFFFFFFFFFFull);
    }
  }

  /* Boot sector. */
  memset(zero, 0, NTFS_CLUSTER_SIZE);
  memcpy(zero + 3, "NTFS    ", 8);
  ntf_st16(zero + 0x0B, NTFS_SECTOR_SIZE);
  zero[0x0D] = NTFS_CLUSTER_SIZE / NTFS_SECTOR_SIZE;
  ntf_st64(zero + 0x28, cluster_count * (NTFS_CLUSTER_SIZE / NTFS_SECTOR_SIZE));
  ntf_st64(zero + 0x30, FMT_MFT_LCN);
  ntf_st64(zero + 0x38, FMT_MIRROR_LCN);
  zero[0x40] = 0xF6u; /* 1024-byte records: 2^-10 clusters */
  zero[0x44] = 0x01u; /* one 4 KiB cluster per index record */
  ntf_st64(zero + 0x48, 0x4E4F5655534F5321ull);
  zero[0x1FE] = 0x55u;
  zero[0x1FF] = 0xAAu;
  if (ntf_write_clusters(fs, 0u, 1u, zero) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }

  /* Record 0: $MFT. */
  rec = mft + 0u;
  fmt_rec_init(rec, 0u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  ntf_st32(val, 0x20u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  {
    UINT32 vl = fmt_filename(val, 5u, "$MFT", 0u,
                             FMT_MFT_RECORDS * NTFS_RECORD_SIZE);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl);
  }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, FMT_MFT_LCN,
                        FMT_MFT_CLUSTERS,
                        FMT_MFT_RECORDS * NTFS_RECORD_SIZE,
                        FMT_MFT_CLUSTERS * NTFS_CLUSTER_SIZE);
  /* $MFT's own allocation bitmap is attribute 0xB0, not a named DATA
   * stream; ntfs-3g opens it as $MFT/$BITMAP. */
  off += fmt_put_nonres(rec, off, NTFS_AT_BITMAP, id++, FMT_MFT_BITMAP_LCN,
                        1u, 128u, NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 1: $MFTMirr. */
  rec = mft + NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 1u, NTFS_REC_IN_USE);
  off = 0x38u;
  id = 1u;
  memset(val, 0, 48u);
  ntf_st32(val, 0x20u);
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  {
    UINT32 vl = fmt_filename(val, 5u, "$MFTMirr", 0u, 4096u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl);
  }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, FMT_MIRROR_LCN,
                        FMT_MIRROR_CLUSTERS, 4096u,
                        FMT_MIRROR_CLUSTERS * NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 2: $LogFile (empty). */
  rec = mft + 2u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 2u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$LogFile", 0u, 0u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_res(rec, off, NTFS_AT_DATA, id++, NULL, 0u);
  fmt_finish(rec, off);

  /* Record 3: $Volume. */
  rec = mft + 3u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 3u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$Volume", 0u, 0u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  memset(val, 0, 14u);
  val[0] = 'N'; val[1] = 0; val[2] = 'o'; val[3] = 0;
  val[4] = 'v'; val[5] = 0; val[6] = 'u'; val[7] = 0;
  val[8] = 's'; val[9] = 0;
  off += fmt_put_res(rec, off, 0x60u, id++, val, 10u);
  memset(val, 0, 12u);
  val[8] = 3u;
  val[9] = 1u;
  off += fmt_put_res(rec, off, 0x70u, id++, val, 12u);
  fmt_finish(rec, off);

  /* Record 4: $AttrDef (empty placeholder). */
  rec = mft + 4u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 4u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$AttrDef", 0u, NTFS_CLUSTER_SIZE);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, attrdef_lcn, 1u,
                        NTFS_CLUSTER_SIZE, NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 5: root directory. */
  rec = mft + 5u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 5u, NTFS_REC_IN_USE | NTFS_REC_DIR);
  memset(val, 0, 48u);
  ntf_st32(val, 0x10u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, ".", 1u, 0u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  { UINT32 vl = fmt_empty_index_alloc(val, NTFS_CLUSTER_SIZE);
    off += fmt_put_res(rec, off, NTFS_AT_INDEX_ROOT, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_INDEX_ALLOC, id++, root_idx_lcn,
                        1u, NTFS_CLUSTER_SIZE, NTFS_CLUSTER_SIZE);
  memset(val, 0, 8u);
  val[0] = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_BITMAP, id++, val, 8u);
  fmt_finish(rec, off);

  /* Record 6: $Bitmap. */
  rec = mft + 6u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 6u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$Bitmap", 0u, bitmap_bytes);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, FMT_BITMAP_LCN,
                        bitmap_clusters, bitmap_bytes,
                        bitmap_clusters * NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 7: $Boot. */
  rec = mft + 7u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 7u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$Boot", 0u, 512u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, 0u, 1u, 512u,
                        NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 10: $UpCase. */
  rec = mft + 10u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 10u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$UpCase", 0u,
                             FMT_UPCASE_CLUSTERS * NTFS_CLUSTER_SIZE);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_DATA, id++, upcase_lcn,
                        FMT_UPCASE_CLUSTERS,
                        FMT_UPCASE_CLUSTERS * NTFS_CLUSTER_SIZE,
                        FMT_UPCASE_CLUSTERS * NTFS_CLUSTER_SIZE);
  fmt_finish(rec, off);

  /* Record 9: $Secure (an empty security descriptor file). */
  rec = mft + 9u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 9u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$Secure", 0u, 0u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  off += fmt_put_res(rec, off, NTFS_AT_DATA, id++, NULL, 0u);
  fmt_finish(rec, off);

  /* Record 11: $Extend, the directory ntfs-3g opens for its metadata. */
  rec = mft + 11u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 11u, NTFS_REC_IN_USE | NTFS_REC_DIR);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  { UINT32 vl = fmt_filename(val, 5u, "$Extend", 1u, 0u);
    off += fmt_put_res(rec, off, NTFS_AT_FILE_NAME, id++, val, vl); }
  { UINT32 vl = fmt_empty_index_alloc(val, NTFS_CLUSTER_SIZE);
    off += fmt_put_res(rec, off, NTFS_AT_INDEX_ROOT, id++, val, vl); }
  off += fmt_put_nonres(rec, off, NTFS_AT_INDEX_ALLOC, id++, extend_idx_lcn,
                        1u, NTFS_CLUSTER_SIZE, NTFS_CLUSTER_SIZE);
  memset(val, 0, 8u);
  val[0] = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_BITMAP, id++, val, 8u);
  fmt_finish(rec, off);

  /* Record 8: $BadClus placeholder. */
  rec = mft + 8u * NTFS_RECORD_SIZE;
  fmt_rec_init(rec, 8u, NTFS_REC_IN_USE);
  memset(val, 0, 48u);
  off = 0x38u;
  id = 1u;
  off += fmt_put_res(rec, off, NTFS_AT_STANDARD_INFO, id++, val, 48u);
  fmt_finish(rec, off);
  /* Free records still need a valid FILE header so allocation can find
   * them; a zeroed slot would look like a corrupt MFT. */
  for (i = 12u; i < FMT_MFT_RECORDS; i++) {
    rec = mft + i * NTFS_RECORD_SIZE;
    fmt_rec_init(rec, i, 0u);
    fmt_finish(rec, 0x38u);
  }

  for (i = 0u; i < FMT_MFT_RECORDS; i++) {
    ntf_fixup_encode(mft + i * NTFS_RECORD_SIZE, NTFS_RECORD_SIZE);
  }

  /* Write the MFT and its four-record mirror. */
  if (ntf_write_clusters(fs, FMT_MFT_LCN, FMT_MFT_CLUSTERS, mft) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }
  if (ntf_write_clusters(fs, FMT_MIRROR_LCN, FMT_MIRROR_CLUSTERS, mft) != 0 ||
      ntf_write_clusters(fs, FMT_MFT_BITMAP_LCN, 1u, mftbmp) != 0 ||
      ntf_write_clusters(fs, attrdef_lcn, 1u, attrdef) != 0 ||
      ntf_write_clusters(fs, upcase_lcn, FMT_UPCASE_CLUSTERS, upcase) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }

  /* Empty INDX blocks for the root and $Extend directories. */
  fmt_indx_init(zero, NTFS_CLUSTER_SIZE);
  fmt_indx_fixup(zero, NTFS_CLUSTER_SIZE);
  if (ntf_write_clusters(fs, root_idx_lcn, 1u, zero) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }
  fmt_indx_init(zero, NTFS_CLUSTER_SIZE);
  fmt_indx_fixup(zero, NTFS_CLUSTER_SIZE);
  if (ntf_write_clusters(fs, extend_idx_lcn, 1u, zero) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }

  /* Bitmap: cluster 0 through the end of the metadata is in use. */
  memset(bmp, 0, bitmap_clusters * NTFS_CLUSTER_SIZE);
  for (lcn = 0u; lcn < data_lcn; lcn++) {
    if (lcn < cluster_count) {
      bmp[lcn / 8u] = (UINT8)(bmp[lcn / 8u] | (1u << (lcn % 8u)));
    }
  }
  if (ntf_write_clusters(fs, FMT_BITMAP_LCN, bitmap_clusters, bmp) != 0) {
    kfree(mft);
    kfree(zero);
    kfree(bmp);
    kfree(mftbmp);
    kfree(upcase);
    kfree(attrdef);
    return -1;
  }

  kfree(mft);
  kfree(zero);
  kfree(bmp);
  kfree(mftbmp);
  kfree(upcase);
  kfree(attrdef);
  return 0;
}
