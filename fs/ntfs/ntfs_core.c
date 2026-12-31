/**
 * Novus OS - NTFS core: boot sector, MFT records, attributes and runs.
 */

#include "kernel.h"
#include "heap.h"
#include "novus/block.h"
#include "ntfs.h"
#include "ntfs_int.h"
#include "lznt1.h"

#define NTFS_READ_MAX_CLUSTERS 128u

int ntf_read_clusters(ntfs_fs_t *fs, UINT64 lcn, UINT64 count, void *buf) {
  UINT64 sectors;
  UINT64 sector;

  if (fs == NULL || fs->dev == NULL || count == 0u) {
    return -1;
  }
  sectors = count * fs->sectors_per_cluster;
  sector = lcn * fs->sectors_per_cluster;
  return blkdev_read(fs->dev, sector, (UINTN)sectors, buf);
}

int ntf_write_clusters(ntfs_fs_t *fs, UINT64 lcn, UINT64 count,
                       const void *buf) {
  UINT64 sectors;
  UINT64 sector;

  if (fs == NULL || fs->dev == NULL || count == 0u) {
    return -1;
  }
  sectors = count * fs->sectors_per_cluster;
  sector = lcn * fs->sectors_per_cluster;
  return blkdev_write(fs->dev, sector, (UINTN)sectors, buf);
}

/* Undo the update-sequence array of one MFT record.
 *
 * Each sector of an NTFS record ends with the record's sequence number; the
 * two bytes it displaced live in the USA array. Reading has to compare the
 * last two bytes of every sector against that number and then put the saved
 * bytes back. This used to compare the *array entries* against it instead -
 * so the comparison failed on every record the driver itself wrote (the
 * array holds the displaced bytes, not the number), the function returned
 * early, and no sector was ever restored. Nothing detected a torn record,
 * and sector-end bytes stayed as the sequence number. */
static int ntf_fixup_read(UINT8 *rec, UINT32 size) {
  UINT16 usa_off = ntf_le16(rec + 4);
  UINT16 usa_cnt = ntf_le16(rec + 6);
  UINT16 usn;
  UINT32 i;

  if (usa_off == 0u || usa_cnt < 2u || (UINT32)usa_off + 2u * usa_cnt > size) {
    return -1;
  }
  usn = ntf_le16(rec + usa_off);
  for (i = 1u; i < usa_cnt; i++) {
    UINT32 at = i * NTFS_SECTOR_SIZE;
    if (at > size) {
      return -1;
    }
    if (ntf_le16(rec + at - 2u) != usn) {
      return -1;
    }
    ntf_st16(rec + at - 2u, ntf_le16(rec + usa_off + 2u * i));
  }
  return 0;
}

void ntf_fixup_encode(UINT8 *rec, UINT32 size) {
  UINT16 usa_off = ntf_le16(rec + 4);
  UINT16 usa_cnt = ntf_le16(rec + 6);
  UINT16 usn;
  UINT32 i;

  if (usa_off == 0u || usa_cnt < 2u || (UINT32)usa_off + 2u * usa_cnt > size) {
    return;
  }
  usn = (UINT16)(ntf_le16(rec + 0x10) + 1u);
  ntf_st16(rec + usa_off, usn);
  for (i = 1u; i < usa_cnt; i++) {
    UINT32 at = i * NTFS_SECTOR_SIZE;
    if (at > size) {
      break;
    }
    ntf_st16(rec + usa_off + 2u * i, ntf_le16(rec + at - 2u));
    ntf_st16(rec + at - 2u, usn);
  }
}

UINT32 ntf_record_from_ref(UINT64 ref) { return (UINT32)(ref & 0xFFFFFFFFFFFFull); }

UINT64 ntf_ref_make(UINT32 rec, UINT16 seq) {
  return (UINT64)rec | ((UINT64)seq << 48);
}

UINT32 ntf_upcase_fallback(UINT32 c) {
  if (c >= 'a' && c <= 'z') {
    return c - 0x20u;
  }
  if (c >= 0xE0u && c <= 0xFEu && c != 0xF7u) {
    return c - 0x20u;
  }
  if (c == 0xFFu) {
    return 0x178u;
  }
  if (c >= 0x3B1u && c <= 0x3C9u) {
    return c == 0x3C2u ? 0x3A3u : c - 0x20u;
  }
  if (c >= 0x430u && c <= 0x44Fu) {
    return c - 0x20u;
  }
  if (c >= 0x450u && c <= 0x45Fu) {
    return c - 0x50u;
  }
  return c;
}

/* Read $UpCase (MFT record 10, $DATA) into the session. Every NTFS name
 * comparison is defined on this table, so the driver has to have it: with
 * nothing but byte comparison "README.TXT" and "readme.txt" were different
 * files, and creating the second spelling put two entries in one directory.
 *
 * A volume with no readable table is not refused - the fallback fold covers
 * the names the formatter writes - but the mount says so once. */
static void ntf_load_upcase(ntfs_fs_t *fs) {
  ntfs_attr_t at;
  UINT16     *tab;
  UINT32      want = NTF_UPCASE_BYTES;
  UINT32      got;

  fs->upcase = NULL;
  fs->upcase_ok = 0u;
  if (ntfs_attr_load(fs, NTFS_UPCASE_RECORD, NTFS_AT_DATA, &at) != 0) {
    kputs("[NTFS] $UpCase missing; names fold ASCII only\n");
    return;
  }
  tab = (UINT16 *)kmalloc(want);
  if (tab == NULL) {
    if (!at.non_resident) {
      kfree(at.value);
      at.value = NULL;
    }
    kputs("[NTFS] $UpCase: out of memory; names fold ASCII only\n");
    return;
  }
  if (at.non_resident) {
    got = (at.data_size < (UINT64)want) ? (UINT32)at.data_size : want;
    if (got < 2u ||
        ntf_run_read(fs, at.runs, at.n_runs, 0u, tab, got) != 0) {
      kfree(tab);
      kputs("[NTFS] $UpCase unreadable; names fold ASCII only\n");
      return;
    }
  } else {
    got = (at.value_len < want) ? at.value_len : want;
    if (got < 2u) {
      kfree(at.value);
      at.value = NULL;
      kfree(tab);
      kputs("[NTFS] $UpCase empty; names fold ASCII only\n");
      return;
    }
    memcpy(tab, at.value, got);
    kfree(at.value);
    at.value = NULL;
  }
  /* kmalloc zeroes, and a zero entry means "no mapping" below, so a table
   * that stops short behaves like the shorter table it is. */
  fs->upcase = tab;
  fs->upcase_ok = (UINT8)(got >= want ? 1u : 0u);
  if (fs->upcase_ok == 0u) {
    kputs("[NTFS] $UpCase short; missing entries fold ASCII\n");
  }
}

/* Resolve an MFT record number to its byte offset through the $MFT runs. */
static int ntf_mft_off(ntfs_fs_t *fs, UINT32 rec, UINT64 *byte_off,
                       UINT64 *lcn, UINT64 *cluster_off) {
  UINT64 off = (UINT64)rec * fs->mft_record_size;
  UINT32 i;

  for (i = 0u; i < fs->mft_n_runs; i++) {
    UINT64 start = fs->mft_runs[i].vcn * fs->cluster_size;
    UINT64 span = fs->mft_runs[i].count * fs->cluster_size;
    if (off >= start && off < start + span) {
      *byte_off = off;
      if (fs->mft_runs[i].sparse) {
        return -1;
      }
      *lcn = fs->mft_runs[i].lcn + (off - start) / fs->cluster_size;
      *cluster_off = (off - start) % fs->cluster_size;
      return 0;
    }
  }
  return -1;
}

int ntfs_record_read(ntfs_fs_t *fs, UINT32 rec, UINT8 *buf) {
  UINT64 off, lcn, coff;
  UINT64 sector;

  if (fs == NULL || buf == NULL || fs->mounted == 0u) {
    return -1;
  }
  if (ntf_mft_off(fs, rec, &off, &lcn, &coff) != 0) {
    return -1;
  }
  sector = lcn * fs->sectors_per_cluster + coff / NTFS_SECTOR_SIZE;
  if (blkdev_read(fs->dev, sector, fs->mft_record_size / NTFS_SECTOR_SIZE,
                  buf) != 0) {
    return -1;
  }
  if (memcmp(buf, "FILE", 4) != 0) {
    return -1;
  }
  /* A record whose sectors do not carry the same sequence number is a torn
   * write. Reporting it as an I/O error is what lets the caller say so
   * instead of indexing names out of a half-written record. */
  if (ntf_fixup_read(buf, fs->mft_record_size) != 0) {
    return -1;
  }
  return 0;
}

int ntfs_record_write(ntfs_fs_t *fs, UINT32 rec, UINT8 *buf) {
  UINT64 off, lcn, coff;
  UINT64 sector;
  UINT8  tmp[NTFS_RECORD_SIZE];

  if (fs == NULL || buf == NULL || fs->mounted == 0u) {
    return -1;
  }
  if (ntf_mft_off(fs, rec, &off, &lcn, &coff) != 0) {
    return -1;
  }
  (void)off;
  memcpy(tmp, buf, fs->mft_record_size);
  ntf_fixup_encode(tmp, fs->mft_record_size);
  sector = lcn * fs->sectors_per_cluster + coff / NTFS_SECTOR_SIZE;
  if (blkdev_write(fs->dev, sector, fs->mft_record_size / NTFS_SECTOR_SIZE,
                   tmp) != 0) {
    return -1;
  }
  fs->dirty = 1u;
  return 0;
}

UINT32 ntf_rec_attr_off(const UINT8 *rec) { return ntf_le16(rec + 0x14); }

UINT32 ntf_attr_size(const UINT8 *a) { return ntf_le32(a + 4); }

static const UINT8 *ntf_attr_find_raw(const UINT8 *rec, UINT32 type,
                                      UINT32 prev) {
  UINT32 off = ntf_rec_attr_off(rec);
  UINT32 used = ntf_le32(rec + 0x18);
  UINT32 seen = 0u;

  while (off + NTFS_ATTR_HDR <= used) {
    const UINT8 *a = rec + off;
    UINT32 t = ntf_le32(a);
    UINT32 len = ntf_le32(a + 4);

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == type) {
      if (seen == prev) {
        return a;
      }
      seen++;
    }
    off += len;
  }
  return NULL;
}

/* Write `now` into the record's $STANDARD_INFORMATION and $FILE_NAME values.
 * Both copies exist (Windows keeps them in step; Explorer sorts and shows the
 * SI one) and this driver wrote neither: every file it created carried
 * 1601-01-01 for all four times, and a file edited in place kept its creation
 * date forever. `birth` also sets created/accessed - only a record built from
 * scratch does that; a later change only moves modified and MFT-changed. */
void ntf_record_stamp(UINT8 *rec, UINT64 now, int birth) {
  UINT32 off;
  UINT32 used;

  if (rec == NULL || now == 0u) {
    return;
  }
  off = ntf_rec_attr_off(rec);
  used = ntf_le32(rec + 0x18);
  while (off + NTFS_ATTR_HDR <= used) {
    UINT8 *a = rec + off;
    UINT32 t = ntf_le32(a);
    UINT32 len = ntf_le32(a + 4);
    UINT32 vlen;
    UINT32 voff;
    UINT8 *v;

    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (off + len > NTFS_RECORD_SIZE) {
      break; /* torn record: nothing past here can be trusted */
    }
    /* Resident only: a non-resident SI/FN value is not a shape NTFS has. */
    if (a[8] != 0u || (t != NTFS_AT_STANDARD_INFO && t != NTFS_AT_FILE_NAME)) {
      off += len;
      continue;
    }
    vlen = ntf_le32(a + 0x10);
    voff = ntf_le16(a + 0x14);
    if (voff < NTFS_ATTR_HDR || voff > len || vlen > len - voff) {
      off += len;
      continue;
    }
    v = a + voff;
    if (t == NTFS_AT_STANDARD_INFO && vlen >= 0x20u) {
      /* created 0x00, modified 0x08, MFT-changed 0x10, accessed 0x18. */
      if (birth != 0) {
        ntf_st64(v + 0x00, now);
      }
      ntf_st64(v + 0x08, now);
      ntf_st64(v + 0x10, now);
      if (birth != 0) {
        ntf_st64(v + 0x18, now);
      }
    } else if (t == NTFS_AT_FILE_NAME && vlen >= 0x28u) {
      /* parent ref 0x00, created 0x08, modified 0x10, MFT-changed 0x18,
       * accessed 0x20 (the value then carries sizes, flags and the name). */
      if (birth != 0) {
        ntf_st64(v + 0x08, now);
      }
      ntf_st64(v + 0x10, now);
      ntf_st64(v + 0x18, now);
      if (birth != 0) {
        ntf_st64(v + 0x20, now);
      }
    }
    off += len;
  }
}

/* Move a directory's own times on because a name was added to it or removed
 * from it. Adding a name rewrites $I30, which is an attribute of the directory
 * record - but the record is written by the index path as a whole and the
 * times inside it were never touched, so a directory kept the moment it was
 * created forever: a watcher polling it, or `ls -l` on the parent, saw nothing
 * change however many files came and went. Only modified / MFT-changed move;
 * a directory's creation time is not a birth every time a file lands in it.
 *
 * The clock is read once per call and a volume that has no time (rtc returns
 * 0) is left exactly as it was, so "no clock" never stamps a confident date.
 * Returns 0 when there was nothing to do or the record was rewritten, -1 when
 * the record could not be read or written. */
int ntf_dir_touch(ntfs_fs_t *fs, UINT32 dir) {
  UINT8  rec[NTFS_RECORD_SIZE];
  UINT64 now = ntf_now_filetime();

  if (fs == NULL || now == 0u) {
    return 0;
  }
  if (ntfs_record_read(fs, dir, rec) != 0) {
    return -1;
  }
  ntf_record_stamp(rec, now, 0);
  return ntfs_record_write(fs, dir, rec);
}

/* Decode a runlist into runs[] (relative VCN starts at zero). */
int ntf_attr_runs(ntfs_fs_t *fs, const UINT8 *a, ntfs_run_t *runs,
                  UINT32 max, UINT32 *n_out, UINT64 *data_size,
                  UINT64 *alloc_size) {
  UINT32 run_off;
  UINT32 at;
  UINT64 vcn = 0u;
  UINT64 lcn = 0u;
  UINT32 n = 0u;
  int    bad = 0;

  if (fs == NULL || a[8] == 0u) {
    return -1;
  }
  run_off = ntf_le16(a + 0x20);
  *data_size = ntf_le64(a + 0x30);
  *alloc_size = ntf_le64(a + 0x28);
  at = run_off;
  while (at < run_off + 0x100u && at < ntf_le32(a + 4)) {
    UINT8 hdr = a[at++];
    UINT32 len_bytes = hdr & 0x0Fu;
    UINT32 off_bytes = (hdr >> 4) & 0x0Fu;
    UINT64 count = 0u;
    INT64  delta = 0;
    UINT32 i;

    if (hdr == 0u || len_bytes == 0u || len_bytes > 8u || off_bytes > 8u) {
      break;
    }
    if (at + len_bytes + off_bytes > ntf_le32(a + 4) ||
        at + len_bytes + off_bytes > NTFS_RECORD_SIZE) {
      bad = 1;
      break;
    }
    for (i = 0u; i < len_bytes; i++) {
      count |= (UINT64)a[at++] << (8u * i);
    }
    for (i = 0u; i < off_bytes; i++) {
      delta |= (INT64)(UINT64)a[at++] << (8u * i);
    }
    if (off_bytes != 0u && (delta & ((INT64)1 << (off_bytes * 8u - 1u)))) {
      delta |= -(INT64)((UINT64)1 << (off_bytes * 8u));
    }
    if (count == 0u || count > fs->cluster_count) {
      bad = 1;
      break;
    }
    if (n >= max) {
      bad = 1; /* truncating an attribute would silently lose blocks */
      break;
    }
    if (off_bytes == 0u) {
      runs[n].lcn = 0u;
      runs[n].vcn = vcn;
      runs[n].count = count;
      runs[n].sparse = 1u;
      n++;
    } else {
      /* A negative delta must not wrap lcn below zero, and the run must
       * stay inside the volume. Without this a crafted runlist makes a
       * write land in the GPT or in the neighbouring partition. */
      if (delta < 0 && (UINT64)(-delta) > lcn) {
        bad = 1;
        break;
      }
      lcn = (UINT64)((INT64)lcn + delta);
      if (lcn > fs->cluster_count ||
          count > fs->cluster_count - lcn) {
        bad = 1;
        break;
      }
      runs[n].lcn = lcn;
      runs[n].vcn = vcn;
      runs[n].count = count;
      runs[n].sparse = 0u;
      n++;
    }
    vcn += count;
  }
  *n_out = n;
  return (bad == 0 && n != 0u) ? 0 : -1;
}

int ntfs_attr_load(ntfs_fs_t *fs, UINT32 rec, UINT32 type, ntfs_attr_t *out) {
  UINT8  buf[NTFS_RECORD_SIZE];
  const UINT8 *a;

  if (out == NULL) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  if (ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  a = ntf_attr_find_raw(buf, type, 0u);
  if (a == NULL) {
    return -1;
  }
  out->type = type;
  out->non_resident = a[8];
  out->flags = ntf_le16(a + 0x0C);
  if (a[8] == 0u) {
    UINT32 voff = ntf_le16(a + 0x14);

    out->value_len = ntf_le32(a + 0x10);
    /* The value offset is on-disk data: a corrupt record must not make the
     * copy read past the 1 KiB record buffer. */
    if (voff < NTFS_ATTR_HDR || voff > NTFS_RECORD_SIZE ||
        out->value_len > NTFS_RECORD_SIZE - voff) {
      return -1;
    }
    out->value = (UINT8 *)kmalloc(out->value_len == 0u ? 1u : out->value_len);
    if (out->value == NULL) {
      return -1;
    }
    memcpy(out->value, a + voff, out->value_len);
  } else {
    if (ntf_attr_runs(fs, a, out->runs, NTFS_MAX_RUNS, &out->n_runs,
                      &out->data_size, &out->alloc_size) != 0) {
      return -1;
    }
    /* Compression unit exponent, used only by the LZNT1 read path. A record
     * without one still reads: see the default in ntf_data_read_lznt1(). */
    out->comp_exp = ntf_le16(a + 0x22);
    /* Initialized size: how much of the stream was ever written. A record that
     * claims more than data_size is corrupt; the read and write paths clamp it
     * rather than trust it. */
    out->init_size = ntf_le64(a + 0x38);
    if (out->init_size > out->data_size) {
      out->init_size = out->data_size;
    }
  }
  return 0;
}

int ntf_run_read(ntfs_fs_t *fs, const ntfs_run_t *runs, UINT32 n_runs,
                 UINT64 off, void *buf, UINT32 len) {
  UINT8 *dst = (UINT8 *)buf;
  UINT32 i;
  UINT32 done = 0u;

  while (done < len) {
    UINT64 want = off + done;
    int    found = 0;

    for (i = 0u; i < n_runs; i++) {
      UINT64 start = runs[i].vcn * fs->cluster_size;
      UINT64 span = runs[i].count * fs->cluster_size;
      if (want >= start && want < start + span) {
        UINT64 in_run = want - start;
        UINT64 lcn = runs[i].lcn + in_run / fs->cluster_size;
        UINT64 coff = in_run % fs->cluster_size;
        UINT32 chunk = (UINT32)(span - in_run);
        if (chunk > len - done) {
          chunk = len - done;
        }
        if (runs[i].sparse) {
          memset(dst + done, 0, chunk);
        } else {
          UINT64 sector = lcn * fs->sectors_per_cluster +
                          coff / NTFS_SECTOR_SIZE;
          UINT32 bytes = chunk;
          UINT32 shift = (UINT32)(coff % NTFS_SECTOR_SIZE);
          if (shift != 0u || (bytes % NTFS_SECTOR_SIZE) != 0u) {
            UINT8  tmp[NTFS_CLUSTER_SIZE];
            UINT32 n;

            /* One bounce buffer of NTFS_CLUSTER_SIZE bytes holds at most
             * sizeof(tmp) - shift usable bytes. The request may be larger:
             * a single 20 KiB read over one run has shift 0 but rounds to
             * 40 sectors, which used to fail the `n * 512 > sizeof(tmp)`
             * check and return -1 - any read whose length was not a
             * multiple of 512 and larger than 4 KiB failed outright.
             * Clamp the step and let the loop continue. */
            if (bytes > (UINT32)sizeof(tmp) - shift) {
              bytes = (UINT32)sizeof(tmp) - shift;
              chunk = bytes;
            }
            n = (shift + bytes + NTFS_SECTOR_SIZE - 1u) / NTFS_SECTOR_SIZE;
            if (blkdev_read(fs->dev, sector, n, tmp) != 0) {
              return -1;
            }
            memcpy(dst + done, tmp + shift, bytes);
          } else if (blkdev_read(fs->dev, sector,
                                 bytes / NTFS_SECTOR_SIZE, dst + done) != 0) {
            return -1;
          }
        }
        done += chunk;
        found = 1;
        break;
      }
    }
    if (found == 0) {
      return -1;
    }
  }
  return 0;
}

int ntf_run_write(ntfs_fs_t *fs, const ntfs_run_t *runs, UINT32 n_runs,
                  UINT64 off, const void *buf, UINT32 len) {
  const UINT8 *src = (const UINT8 *)buf;
  UINT32 i;
  UINT32 done = 0u;

  while (done < len) {
    UINT64 want = off + done;
    int    found = 0;

    for (i = 0u; i < n_runs; i++) {
      UINT64 start = runs[i].vcn * fs->cluster_size;
      UINT64 span = runs[i].count * fs->cluster_size;
      if (want >= start && want < start + span) {
        UINT64 in_run = want - start;
        UINT64 lcn = runs[i].lcn + in_run / fs->cluster_size;
        UINT64 coff = in_run % fs->cluster_size;
        UINT32 chunk = (UINT32)(span - in_run);
        if (chunk > len - done) {
          chunk = len - done;
        }
        if (runs[i].sparse) {
          return -1;
        }
        {
          UINT64 sector = lcn * fs->sectors_per_cluster +
                          coff / NTFS_SECTOR_SIZE;
          UINT32 bytes = chunk;
          UINT32 shift = (UINT32)(coff % NTFS_SECTOR_SIZE);
          if (shift != 0u || (bytes % NTFS_SECTOR_SIZE) != 0u) {
            UINT8  tmp[NTFS_CLUSTER_SIZE];
            UINT32 n;

            /* Same clamp as the read path: a write longer than one bounce
             * buffer must go out in several steps, not fail. */
            if (bytes > (UINT32)sizeof(tmp) - shift) {
              bytes = (UINT32)sizeof(tmp) - shift;
              chunk = bytes;
            }
            n = (shift + bytes + NTFS_SECTOR_SIZE - 1u) / NTFS_SECTOR_SIZE;
            if (blkdev_read(fs->dev, sector, n, tmp) != 0) {
              return -1;
            }
            memcpy(tmp + shift, src + done, bytes);
            if (blkdev_write(fs->dev, sector, n, tmp) != 0) {
              return -1;
            }
          } else if (blkdev_write(fs->dev, sector,
                                  bytes / NTFS_SECTOR_SIZE, src + done) != 0) {
            return -1;
          }
        }
        done += chunk;
        found = 1;
        break;
      }
    }
    if (found == 0) {
      return -1;
    }
  }
  fs->dirty = 1u;
  return 0;
}

/* Zero a byte range inside a runlist, skipping sparse runs (they already read
 * as zeros).  Used before a write that lands past the current end of a
 * non-resident file: the clusters between data_size and the new write can be
 * already allocated (preallocated tail) and hold whatever used to be on disk,
 * and a hole has to read as zeros, not as that stale contents. */
static int ntf_zero_gap(ntfs_fs_t *fs, const ntfs_run_t *runs, UINT32 n_runs,
                        UINT64 off, UINT64 len) {
  UINT8  *zb;
  UINT32  i;

  if (len == 0u) {
    return 0;
  }
  if (off > ~(UINT64)0u - len) {
    return -1;
  }
  zb = (UINT8 *)kmalloc(fs->cluster_size);
  if (zb == NULL) {
    return -1;
  }
  memset(zb, 0, fs->cluster_size);
  while (len != 0u) {
    int found = 0;

    for (i = 0u; i < n_runs; i++) {
      UINT64 start = runs[i].vcn * (UINT64)fs->cluster_size;
      UINT64 span = runs[i].count * (UINT64)fs->cluster_size;

      if (off >= start && off < start + span) {
        UINT64 avail = start + span - off;
        UINT64 chunk = (avail < len) ? avail : len;

        if (chunk > fs->cluster_size) {
          chunk = fs->cluster_size;
        }
        if (runs[i].sparse == 0u &&
            ntf_run_write(fs, runs, n_runs, off, zb, (UINT32)chunk) != 0) {
          kfree(zb);
          return -1;
        }
        off += chunk;
        len -= chunk;
        found = 1;
        break;
      }
    }
    if (found == 0) {
      kfree(zb);
      return -1;
    }
  }
  kfree(zb);
  return 0;
}

int ntfs_data_size(ntfs_fs_t *fs, UINT32 rec, UINT64 *size) {
  UINT8  buf[NTFS_RECORD_SIZE];
  const UINT8 *a;

  if (size == NULL || ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  a = ntf_attr_find_raw(buf, NTFS_AT_DATA, 0u);
  if (a == NULL) {
    *size = 0u;
    return 0;
  }
  *size = (a[8] != 0u) ? ntf_le64(a + 0x30) : ntf_le32(a + 0x10);
  return 0;
}

/* NTFS $DATA can name a stream whose bytes on the medium are not the file's
 * bytes: attribute flag 0x0001 means LZNT1 (the stream is cut into compression
 * units of 2^comp_exp clusters), flag 0x4000 means EFS. This driver reads the
 * first and refuses the second; neither can be written, see
 * ntf_data_unwritable().
 *
 * LZNT1 used to be refused outright. A refusal is far better than what the
 * driver did before it looked at the flags at all - it walked the runlist and
 * handed back the *encoded* bytes as file content, so a compressed file copied
 * out looking complete and being garbage - but "cannot read it" still left
 * whole directories unreachable, and a compressed file is the ordinary shape
 * of a Windows game archive, log or installer payload. The decoder is in
 * fs/ntfs/lznt1.c; what is here is the unit walk.
 *
 * A compression unit has exactly three shapes, and the runlist is what tells
 * them apart:
 *   - fully allocated (2^exp clusters): the encoder could not shrink it, so
 *     the unit is stored raw and needs no decoding;
 *   - partially allocated (k < 2^exp clusters, in the one run that starts at
 *     the unit's first cluster): the k clusters hold an LZNT1 stream that
 *     decodes to the whole unit;
 *   - not allocated at all: the unit is zeroes, and the VCN gap is how the
 *     runlist says so.
 * Windows never splits one compressed unit across two runs, and a unit whose
 * clusters start at some VCN other than its own is not a shape the encoder
 * produces: both are refused rather than decoded into nonsense.
 *
 * Resident data is never encoded - LZNT1 only applies once the value had to
 * live in clusters - so the walk only ever runs on the non-resident path.
 */

/* Write and truncate still refuse an encoded stream: reading it is one thing,
 * producing an LZNT1 unit again is another, and a plain write into a compressed
 * stream would leave a file whose layout says "compressed" while its bytes are
 * not. One capped line per cause. */
static int ntf_data_unwritable(UINT16 flags, UINT32 rec) {
  static UINT32 reported;

  if ((flags & (NTFS_ATTR_F_COMPRESSED | NTFS_ATTR_F_ENCRYPTED)) == 0u) {
    return 0;
  }
  if (reported < 8u) {
    reported++;
    kputs("[NTFS] record ");
    kputs_hex(rec);
    kputs(((flags & NTFS_ATTR_F_ENCRYPTED) != 0u)
              ? " is EFS-encrypted; this driver cannot write it, refusing\n"
              : " is LZNT1-compressed; this driver cannot re-encode it, refusing\n");
  }
  return 1;
}

/* EFS has no decoder here, so a read still has to refuse - and name the flag
 * that caused it rather than answering a bare -1. Capped like every other
 * NTFS complaint. */
static void ntf_data_encrypted(UINT32 rec) {
  static UINT32 reported;

  if (reported >= 8u) {
    return;
  }
  reported++;
  kputs("[NTFS] record ");
  kputs_hex(rec);
  kputs(" is EFS-encrypted; this driver cannot decode it, refusing\n");
}

/* A stream whose flag says LZNT1 but whose bytes are not a well-formed LZNT1
 * stream: refuse the read instead of handing over the prefix the decoder
 * managed before it hit the damage. */
static void ntf_data_lznt1_bad(UINT32 rec) {
  static UINT32 reported;

  if (reported >= 8u) {
    return;
  }
  reported++;
  kputs("[NTFS] record ");
  kputs_hex(rec);
  kputs(" is LZNT1-compressed and a compression unit does not decode, "
        "refusing\n");
}

#define NTFS_COMP_DEFAULT_EXP 4u /* 16 clusters: what Windows writes */
#define NTFS_COMP_MAX_EXP     6u /* 64 clusters = 256 KiB: the largest unit
                                  * this driver buffers twice over */

/* Read `len` bytes at `off` from an LZNT1 stream, one compression unit at a
 * time. `off`/`len` are already clamped to the stream's data size by the
 * caller. */
static int ntf_data_read_lznt1(ntfs_fs_t *fs, UINT32 rec, const ntfs_attr_t *at,
                               UINT64 off, void *buf, UINT32 len) {
  UINT8 *dst = (UINT8 *)buf;
  UINT32 exp = (at->comp_exp != 0u) ? at->comp_exp : NTFS_COMP_DEFAULT_EXP;
  UINT64 unit_clusters;
  UINT64 unit_bytes;
  UINT8 *raw;
  UINT8 *dec;
  UINT32 done = 0u;

  if (exp > NTFS_COMP_MAX_EXP || fs->cluster_size == 0u) {
    kputs("[NTFS] LZNT1 stream with an unsupported compression unit, "
          "refusing\n");
    return -1;
  }
  unit_clusters = (UINT64)1u << exp;
  unit_bytes = unit_clusters * (UINT64)fs->cluster_size;
  raw = (UINT8 *)kmalloc(unit_bytes);
  dec = (UINT8 *)kmalloc(unit_bytes);
  if (raw == NULL || dec == NULL) {
    kfree(raw);
    kfree(dec);
    return -1;
  }
  while (done < len) {
    UINT64 pos = off + (UINT64)done;
    UINT64 ustart = pos - (pos % unit_bytes);
    UINT64 vcn0 = ustart / (UINT64)fs->cluster_size;
    UINT64 allocated = 0u;
    UINT32 i;
    UINT64 in_unit;
    UINT32 chunk;

    for (i = 0u; i < at->n_runs; i++) {
      UINT64 r0 = at->runs[i].vcn;
      UINT64 r1 = at->runs[i].vcn + at->runs[i].count;
      UINT64 lo = (r0 > vcn0) ? r0 : vcn0;
      UINT64 hi = (r1 < vcn0 + unit_clusters) ? r1 : vcn0 + unit_clusters;

      if (hi <= lo) {
        continue;
      }
      allocated += hi - lo;
    }
    if (allocated == 0u) {
      /* Sparse unit: all-zero data is stored by not allocating it. */
      memset(dec, 0, (UINTN)unit_bytes);
    } else if (allocated == unit_clusters) {
      /* Raw unit: walk the run list, its clusters may come from several. */
      if (ntf_run_read(fs, at->runs, at->n_runs, ustart, dec,
                       (UINT32)unit_bytes) != 0) {
        goto fail;
      }
    } else {
      UINT32 got = 0u;
      UINT64 expect = vcn0; /* next VCN the payload still has to cover */
      UINT64 end = vcn0 + allocated;
      int    tiled = 1;

      /* The compressed bytes of a unit are the clusters that *are* allocated
       * in it, read in VCN order. Windows normally keeps a unit in one
       * extent, but nothing in the format promises that: a file compressed on
       * a fragmented volume, or extended after it was compressed, can have
       * its unit split across several runs. Walking the run list instead of
       * demanding one run means those files read too; the price is having to
       * prove the payload is one contiguous stretch with no hole inside it,
       * because a hole would shift every byte behind it. */
      for (i = 0u; i < at->n_runs && expect < end; i++) {
        UINT64 r0 = at->runs[i].vcn;
        UINT64 r1 = r0 + at->runs[i].count;

        if (r1 <= expect) {
          continue; /* entirely before the payload */
        }
        if (r0 > expect || at->runs[i].sparse != 0u) {
          tiled = 0; /* hole inside the payload */
          break;
        }
        expect = (r1 < end) ? r1 : end;
      }
      if (tiled == 0 || expect != end) {
        ntf_data_lznt1_bad(rec);
        goto fail;
      }
      if (ntf_run_read(fs, at->runs, at->n_runs, ustart, raw,
                       (UINT32)(allocated * fs->cluster_size)) != 0) {
        goto fail;
      }
      if (lznt1_decompress(raw, (UINT32)(allocated * fs->cluster_size), dec,
                           (UINT32)unit_bytes, &got) != 0) {
        ntf_data_lznt1_bad(rec);
        goto fail;
      }
      /* The encoder fills the unit's tail with zeroes once the file ends: the
       * bytes past the stream are the file's zeros, not garbage. */
      if ((UINT64)got < unit_bytes) {
        memset(dec + got, 0, (UINTN)(unit_bytes - (UINT64)got));
      }
    }
    in_unit = pos - ustart;
    chunk = (UINT32)(unit_bytes - in_unit);
    if (chunk > len - done) {
      chunk = len - done;
    }
    memcpy(dst + done, dec + in_unit, chunk);
    done += chunk;
  }
  kfree(raw);
  kfree(dec);
  return (int)done;
fail:
  kfree(raw);
  kfree(dec);
  return -1;
}

int ntfs_data_read(ntfs_fs_t *fs, UINT32 rec, UINT64 off, void *buf,
                   UINT32 len) {
  UINT8  rbuf[NTFS_RECORD_SIZE];
  const UINT8 *a;
  UINT64 size;

  if (buf == NULL || len == 0u || ntfs_record_read(fs, rec, rbuf) != 0) {
    return -1;
  }
  a = ntf_attr_find_raw(rbuf, NTFS_AT_DATA, 0u);
  if (a == NULL) {
    return -1;
  }
  if (a[8] == 0u) {
    UINT32 vlen = ntf_le32(a + 0x10);
    UINT32 voff = ntf_le16(a + 0x14);
    if (voff < NTFS_ATTR_HDR || voff > NTFS_RECORD_SIZE ||
        vlen > NTFS_RECORD_SIZE - voff) {
      return -1;
    }
    if (off >= vlen) {
      return 0;
    }
    if (off + len > vlen) {
      len = (UINT32)(vlen - off);
    }
    memcpy(buf, a + voff + off, len);
    return (int)len;
  }
  size = ntf_le64(a + 0x30);
  if (off >= size) {
    return 0;
  }
  /* EFS is still a refusal: there is no decoder for it here. */
  if ((ntf_le16(a + 0x0C) & NTFS_ATTR_F_ENCRYPTED) != 0u) {
    ntf_data_encrypted(rec);
    return -1;
  }
  if (off + len > size) {
    len = (UINT32)(size - off);
  }
  {
    ntfs_attr_t at;
    /* Valid data length (attribute header 0x38, Initialized Size). The bytes
     * between it and data_size belong to the file but were never written: the
     * media there still holds whatever the clusters held before they were
     * allocated - a freed file's body, or another file's data. NTFS says a read
     * of that range answers zeros, and this driver only ever reads it from the
     * medium, so a preallocated tail (SetFileValidData, a resumed download, a
     * stream resized by a writer that zero-fills lazily) handed back stale
     * bytes as file content - the same quiet leak the ext4 unwritten-extent
     * path had. The write path here already keeps 0x38 in step with data_size;
     * this is the reading half of that contract.
     *
     * A record that claims more initialised data than data is corrupt: clamp it
     * to data_size rather than trust a field that would let the read walk past
     * the file. */
    UINT64 vdl = ntf_le64(a + 0x38);
    UINT32 tail = 0u;   /* request bytes past the valid length */
    UINT32 want = len;
    int    rc;

    if (vdl > size) {
      vdl = size;
    }
    if (off >= vdl) {
      memset(buf, 0, len);
      return (int)len;
    }
    if (off + len > vdl) {
      tail = (UINT32)(off + len - vdl);
      want = len - tail;
    }
    if (ntfs_attr_load(fs, rec, NTFS_AT_DATA, &at) != 0 ||
        at.non_resident == 0u) {
      kfree(at.value);
      return -1;
    }
    if ((at.flags & NTFS_ATTR_F_COMPRESSED) != 0u) {
      rc = ntf_data_read_lznt1(fs, rec, &at, off, buf, want);
    } else if (ntf_run_read(fs, at.runs, at.n_runs, off, buf, want) != 0) {
      rc = -1;
    } else {
      rc = (int)want;
    }
    kfree(at.value);
    if (rc < 0) {
      return rc;
    }
    if (tail != 0u) {
      memset((UINT8 *)buf + want, 0, tail);
    }
    return (int)len;
  }
}

/* One line per cause, capped, for the non-resident write path below. */
static void ntf_why_log(const char *prefix, const char *why) {
  static UINT32 reported;
  static const char *last;

  if (reported >= 8u) {
    return;
  }
  if (last == why) {
    return;
  }
  last = why;
  reported++;
  kputs(prefix);
  kputs(why);
  kputs("\n");
}

static void ntf_data_log(const char *why) {
  ntf_why_log("[NTFS] non-resident write incomplete: ", why);
}

/* Truncate refusals get their own prefix: the write-path wording ("write
 * incomplete") reads as a bug in the log when the caller only emptied a file. */
static void ntf_trunc_log(const char *why) {
  ntf_why_log("[NTFS] truncate refused: ", why);
}

static UINT32 ntf_rec_align8(UINT32 v) { return (v + 7u) & ~7u; }

/* Bytes needed for one runlist length field. */
static UINT32 ntf_run_len_bytes(UINT64 v) {
  UINT32 n = 1u;

  while (n < 8u && (v >> (8u * n)) != 0u) {
    n++;
  }
  return n;
}

/* Bytes needed for a signed runlist offset (two's complement, sign extended). */
static UINT32 ntf_run_off_bytes(INT64 v) {
  UINT32 n = 1u;

  while (n < 8u) {
    INT64 lim = (INT64)1 << (8u * n - 1u);
    if (v >= -lim && v < lim) {
      break;
    }
    n++;
  }
  return n;
}

/* Encode runs[] as an NTFS runlist (with its terminating zero byte). Returns
 * the byte count, or 0 when it does not fit in `cap`. */
static UINT32 ntf_runlist_encode(UINT8 *out, UINT32 cap, const ntfs_run_t *runs,
                                 UINT32 n) {
  UINT32 at = 0u;
  UINT64 prev = 0u;
  UINT32 i;

  for (i = 0u; i < n; i++) {
    UINT64 count = runs[i].count;
    UINT32 lb = ntf_run_len_bytes(count);
    INT64  delta = (INT64)runs[i].lcn - (INT64)prev;
    UINT32 ob = runs[i].sparse ? 0u : ntf_run_off_bytes(delta);
    UINT32 k;

    if (count == 0u || at + 1u + lb + ob > cap) {
      return 0u;
    }
    out[at++] = (UINT8)((lb & 0x0Fu) | ((ob & 0x0Fu) << 4));
    for (k = 0u; k < lb; k++) {
      out[at++] = (UINT8)((count >> (8u * k)) & 0xFFu);
    }
    for (k = 0u; k < ob; k++) {
      out[at++] = (UINT8)((((UINT64)delta) >> (8u * k)) & 0xFFu);
    }
    if (!runs[i].sparse) {
      prev = runs[i].lcn;
    }
  }
  if (at >= cap) {
    return 0u;
  }
  out[at++] = 0u;
  return at;
}

/* Give back the clusters of the runs this call appended (indices
 * `from`..`to-1`); the runs that were already in the record are untouched. */
static void ntf_extend_release(ntfs_fs_t *fs, const ntfs_run_t *runs,
                               UINT32 from, UINT32 to) {
  UINT32 i;

  for (i = from; i < to; i++) {
    (void)ntf_cluster_free(fs, runs[i].lcn, runs[i].count);
  }
}

/* Rewrite the record's non-resident $DATA runlist. `alloc_bytes` is what the
 * attribute's allocated size has to say: the clusters the file really owns,
 * which is not the VCN range when the runlist has holes.
 *
 * Shared by the two writers that change a runlist (append past the layout and
 * hole filling), so both leave the record in the same shape. Returns 0 when
 * the record now holds the runs, -1 when nothing was written. */
static int ntf_data_store_runs(ntfs_fs_t *fs, UINT32 rec,
                               const ntfs_run_t *runs, UINT32 nr,
                               UINT64 alloc_bytes) {
  UINT8  recbuf[NTFS_RECORD_SIZE];
  UINT8  out[NTFS_RECORD_SIZE];
  UINT8  na[0x40u + 0x100u];
  UINT64 vcn_end = 0u;
  UINT32 nl;
  UINT32 nattr;
  UINT32 off_a = 0u;
  UINT32 alen = 0u;
  UINT32 used;
  UINT32 tail;
  UINT32 o;
  UINT32 i;
  int    found = 0;

  if (nr == 0u || nr > NTFS_MAX_RUNS) {
    return -1;
  }
  for (i = 0u; i < nr; i++) {
    if (runs[i].count == 0u) {
      return -1;
    }
    vcn_end += runs[i].count;
  }
  if (vcn_end == 0u || vcn_end > 0x100000000ULL) {
    return -1;
  }
  memset(na, 0, sizeof(na));
  nl = ntf_runlist_encode(na + 0x40, sizeof(na) - 0x40u, runs, nr);
  if (nl == 0u) {
    ntf_data_log("runlist for the new extent does not fit an attribute");
    return -1;
  }
  nattr = ntf_rec_align8(0x40u + nl);

  if (ntfs_record_read(fs, rec, recbuf) != 0) {
    return -1;
  }
  used = ntf_le32(recbuf + 0x18);
  o = ntf_rec_attr_off(recbuf);
  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(recbuf + o);
    UINT32 l = ntf_le32(recbuf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    if (t == NTFS_AT_DATA && recbuf[o + 8] != 0u) {
      off_a = o;
      alen = l;
      found = 1;
      break;
    }
    o += l;
  }
  if (found == 0 || alen < 0x40u) {
    return -1;
  }
  tail = used - (off_a + alen);
  if (off_a + nattr + tail + 8u > NTFS_RECORD_SIZE) {
    ntf_data_log("no room in the record for a longer runlist");
    return -1;
  }
  /* The whole non-resident header, not just its first 0x18 bytes: the data and
   * initialised sizes at 0x30/0x38 live past that, and leaving them zero made
   * the write path shrink a file to whatever the next write happened to cover. */
  memcpy(na, recbuf + off_a, 0x40u);
  ntf_st32(na + 4, nattr);
  ntf_st16(na + 0x20, 0x40u);
  ntf_st64(na + 0x18, vcn_end - 1u);
  ntf_st64(na + 0x28, alloc_bytes);
  memset(out, 0, sizeof(out));
  memcpy(out, recbuf, off_a);
  memcpy(out + off_a, na, nattr);
  memcpy(out + off_a + nattr, recbuf + off_a + alen, tail);
  ntf_st32(out + 0x18, used - alen + nattr);
  if (ntfs_record_write(fs, rec, out) != 0) {
    ntf_data_log("record refused the longer runlist");
    return -1;
  }
  return 0;
}

/* Back the holes a write lands in with real clusters.
 *
 * A hole is a run with no location: those VCNs own no cluster and read as
 * zeros, and `ntf_run_write` refuses a sparse run. So every write that touched
 * a hole failed - not only a seek into a punched-out region, but any write
 * anywhere in a file that had one, because the runlist walk hits the hole.
 * `dd conv=notrunc seek=`, a journal growing over a hole, a file Windows
 * created with SetEndOfFile and then wrote into: all of them got -1.
 *
 * The holes the write range covers are claimed cluster by cluster (never the
 * whole hole, so a 1 GiB hole is not materialised for a 4 KiB write), the new
 * clusters are zeroed first - the part of the hole the write does not cover has
 * to keep reading as zeros - and only then is the runlist rewritten. A record
 * that cannot hold the longer list, or a volume out of clusters, gives the
 * clusters back and leaves the file exactly as it was.
 *
 * `at` is the runlist as loaded; the caller reloads it afterwards. */
static int ntf_data_fill_holes(ntfs_fs_t *fs, UINT32 rec, UINT64 off,
                               UINT32 len, const ntfs_attr_t *at) {
  ntfs_run_t runs[NTFS_MAX_RUNS];
  ntfs_run_t added[NTFS_MAX_RUNS];
  UINT8     *cb;
  UINT64     cs = fs->cluster_size;
  UINT64     lo = off / cs;
  UINT64     hi = (off + (UINT64)len + cs - 1u) / cs; /* exclusive */
  UINT64     c = 0u;
  UINT64     real_cl = 0u;
  UINT32     nr = 0u;
  UINT32     nadd = 0u;
  UINT32     i;
  int        hit = 0;
  int        ret = -1;

  if (at->n_runs == 0u || at->n_runs > NTFS_MAX_RUNS || hi <= lo ||
      hi > 0x100000000ULL) {
    return -1;
  }
  cb = (UINT8 *)kmalloc(cs);
  if (cb == NULL) {
    return -1;
  }
  memset(cb, 0, cs);
  for (i = 0u; i < at->n_runs; i++) {
    UINT64 s = c;
    UINT64 e = c + at->runs[i].count;
    UINT64 m0;
    UINT64 m1;

    c = e;
    if (at->runs[i].count == 0u) {
      goto fail;
    }
    if (at->runs[i].sparse == 0u) {
      if (nr >= NTFS_MAX_RUNS) {
        goto fail;
      }
      runs[nr++] = at->runs[i];
      real_cl += at->runs[i].count;
      continue;
    }
    if (e <= lo || s >= hi) {
      if (nr >= NTFS_MAX_RUNS) {
        goto fail;
      }
      runs[nr++] = at->runs[i];
      continue;
    }
    hit = 1;
    m0 = (s > lo) ? s : lo;
    m1 = (e < hi) ? e : hi;
    if (m0 > s) {
      /* The front of the hole stays a hole. */
      if (nr >= NTFS_MAX_RUNS) {
        goto fail;
      }
      runs[nr].lcn = 0u;
      runs[nr].vcn = s;
      runs[nr].count = m0 - s;
      runs[nr].sparse = 1u;
      nr++;
    }
    while (m0 < m1) {
      UINT64 want = m1 - m0;
      UINT64 lcn = 0u;
      UINT64 got = 0u;
      UINT64 k;

      /* Ask for a run of the whole remainder first; a fragmented volume
       * answers with the longest run it has, as it does when appending. */
      while (want != 0u) {
        if (ntf_cluster_alloc(fs, want, &lcn) == 0) {
          got = want;
          break;
        }
        want--;
      }
      if (got == 0u) {
        ntf_data_log("no free clusters to back the hole");
        goto fail;
      }
      for (k = 0u; k < got; k++) {
        if (ntf_write_clusters(fs, lcn + k, 1u, cb) != 0) {
          (void)ntf_cluster_free(fs, lcn, k);
          ntf_data_log("zeroing the new clusters failed");
          goto fail;
        }
      }
      if (nr >= NTFS_MAX_RUNS) {
        (void)ntf_cluster_free(fs, lcn, got);
        goto fail;
      }
      runs[nr].lcn = lcn;
      runs[nr].vcn = m0;
      runs[nr].count = got;
      runs[nr].sparse = 0u;
      nr++;
      added[nadd].lcn = lcn;
      added[nadd].vcn = m0;
      added[nadd].count = got;
      added[nadd].sparse = 0u;
      nadd++;
      real_cl += got;
      m0 += got;
    }
    if (e > m1) {
      /* The tail of the hole stays a hole. */
      if (nr >= NTFS_MAX_RUNS) {
        goto fail;
      }
      runs[nr].lcn = 0u;
      runs[nr].vcn = m1;
      runs[nr].count = e - m1;
      runs[nr].sparse = 1u;
      nr++;
    }
  }
  if (hit != 0 &&
      ntf_data_store_runs(fs, rec, runs, nr, real_cl * cs) != 0) {
    goto fail;
  }
  ret = 0;
  goto out;

fail:
  for (i = 0u; i < nadd; i++) {
    (void)ntf_cluster_free(fs, added[i].lcn, added[i].count);
  }
  ret = -1;
out:
  kfree(cb);
  return ret;
}

/* Grow a non-resident $DATA so that a write of `len` bytes at `off` fits,
 * then write those bytes. Clusters are claimed first, the runlist in the
 * record is rewritten with the new run, and only then does the data go out -
 * so a record that cannot hold the longer runlist refuses before any cluster
 * is committed to it.
 *
 * Before this the write path answered -1 for anything past `alloc_size`:
 * a file could be created with content but never appended to, and `cp` of a
 * larger file into a small one simply failed. */
static int ntf_data_extend(ntfs_fs_t *fs, UINT32 rec, UINT64 off,
                           const void *buf, UINT32 len, const ntfs_attr_t *at) {
  ntfs_run_t runs[NTFS_MAX_RUNS];
  UINT64     need = off + (UINT64)len;
  UINT64     old_cl = (at->alloc_size + fs->cluster_size - 1u) /
                      fs->cluster_size;
  UINT64     new_cl = (need + fs->cluster_size - 1u) / fs->cluster_size;
  UINT64     vcn_end = 0u;   /* VCNs the runlist covers, holes included */
  UINT64     real_cl = 0u;   /* clusters the file actually owns */
  UINT64     grow_from;
  UINT64     delta;
  UINT64     remaining;
  UINT64     vcn;
  UINT64     i;
  UINT32     nr;
  UINT8     *cb;
  UINT8      holey = 0u;

  if (at->n_runs == 0u || at->n_runs >= NTFS_MAX_RUNS) {
    return -1;
  }
  for (i = 0u; i < at->n_runs; i++) {
    runs[i] = at->runs[i];
    vcn_end += at->runs[i].count;
    if (at->runs[i].sparse) {
      holey = 1u;
    } else {
      real_cl += at->runs[i].count;
    }
  }
  /* A file with holes covers more VCNs than it owns clusters, so "the end of
   * the allocated clusters" is not where its layout stops. Appending to a
   * sparse file used to be refused outright, which made every sparse file
   * read-only past its allocation: `cat >>` on one failed, and so did any
   * program that wrote past the bytes it had actually stored.
   *
   * A write that starts inside a hole has already had the hole backed with
   * clusters by the caller (`ntf_data_fill_holes`), so the only growth left
   * here starts at the end of the layout - holes count, they are part of it. */
  grow_from = (holey != 0u) ? vcn_end : old_cl;
  if (new_cl <= grow_from) {
    return -1;
  }
  delta = new_cl - grow_from;
  /* Claim the clusters as one run when the volume can give one, otherwise as
   * whatever contiguous runs it still has. The old code asked the allocator
   * for one run of `delta` and gave up if that failed, so a volume whose free
   * space was a row of single clusters answered "no free clusters" for an
   * append it had room for - `cat >>` died with space left on the disk. */
  cb = (UINT8 *)kmalloc(fs->cluster_size);
  if (cb == NULL) {
    return -1;
  }
  memset(cb, 0, fs->cluster_size);
  nr = at->n_runs;
  vcn = grow_from;
  remaining = delta;
  while (remaining != 0u) {
    UINT64 want = remaining;
    UINT64 run_lcn = 0u;
    UINT64 got = 0u;
    UINT64 k;

    while (want != 0u) {
      if (ntf_cluster_alloc(fs, want, &run_lcn) == 0) {
        got = want;
        break;
      }
      want--;
    }
    if (got == 0u) {
      ntf_extend_release(fs, runs, at->n_runs, nr);
      kfree(cb);
      ntf_data_log("no free clusters to grow the file");
      return -1;
    }
    /* Whatever the clusters held before, the gap between the old end and this
     * write must read as zeros - and a write that only covers part of the new
     * tail must not expose them. */
    for (k = 0u; k < got; k++) {
      if (ntf_write_clusters(fs, run_lcn + k, 1u, cb) != 0) {
        (void)ntf_cluster_free(fs, run_lcn, got);
        ntf_extend_release(fs, runs, at->n_runs, nr);
        kfree(cb);
        return -1;
      }
    }
    if (nr + 1u > NTFS_MAX_RUNS) {
      (void)ntf_cluster_free(fs, run_lcn, got);
      ntf_extend_release(fs, runs, at->n_runs, nr);
      kfree(cb);
      ntf_data_log("the file would need more extents than the record holds");
      return -1;
    }
    runs[nr].lcn = run_lcn;
    runs[nr].vcn = vcn;
    runs[nr].count = got;
    runs[nr].sparse = 0u;
    nr++;
    vcn += got;
    remaining -= got;
  }
  kfree(cb);
  /* Allocated size counts the clusters the file owns, not the VCNs it covers:
   * a hole owns none, so `new_cl * cluster_size` would claim space the volume
   * never handed out and the next mount would read the file as corrupt. */
  if (ntf_data_store_runs(fs, rec, runs, nr,
                          (real_cl + delta) * fs->cluster_size) != 0) {
    ntf_extend_release(fs, runs, at->n_runs, nr);
    return -1;
  }
  if (ntf_run_write(fs, runs, nr, off, buf, len) != 0) {
    ntf_data_log("write into the new extent failed");
    return -1;
  }
  return 0;
}

/* Move a resident $DATA out of the record so the file can hold more than the
 * capacity reserved at create (700 bytes).
 *
 * A small file keeps its content inside its MFT record, and the write path can
 * grow that value in place only up to the reserved slack; past it the write
 * answered -1 for good, so a 700-byte file could never become 701 bytes - `cp`
 * of a larger file onto it, `cat >>` and any program appending to its own
 * output all failed permanently. Growing has to change the attribute kind.
 *
 * The clusters are claimed and filled first (resident value, the new bytes,
 * everything else zeroed so the gap reads as zeros), the record is rewritten
 * last. A record that cannot hold the runlist, or a volume with no room, gives
 * the clusters back and leaves the file exactly as it was. */
static int ntf_data_promote(ntfs_fs_t *fs, UINT32 rec, UINT64 off,
                            const void *buf, UINT32 len) {
  UINT8      recbuf[NTFS_RECORD_SIZE];
  UINT8      out[NTFS_RECORD_SIZE];
  UINT8      na[0x40u + 0x100u];
  ntfs_run_t run;
  UINT64     new_len;
  UINT64     clusters;
  UINT64     alloc;
  UINT64     lcn = 0u;
  UINT64     i;
  UINT32     off_a = 0u;
  UINT32     alen = 0u;
  UINT32     voff = 0u;
  UINT32     vlen = 0u;
  UINT32     used;
  UINT32     tail;
  UINT32     nattr;
  UINT32     nl;
  UINT32     o;
  UINT8     *cb;
  int        found = 0;

  if (ntfs_record_read(fs, rec, recbuf) != 0) {
    return -1;
  }
  used = ntf_le32(recbuf + 0x18);
  o = ntf_rec_attr_off(recbuf);
  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(recbuf + o);
    UINT32 l = ntf_le32(recbuf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    /* The conversion changes where every later attribute sits; an attribute
     * list records those offsets, so the record can no longer be edited this
     * way. Nothing here builds one, but a record written by Windows can have
     * it, and silently moving attributes under a stale list is corrupting. */
    if (t == NTFS_AT_ATTRIBUTE_LIST) {
      ntf_data_log("record has an attribute list; conversion refused");
      return -1;
    }
    if (t == NTFS_AT_DATA && recbuf[o + 8] == 0u && found == 0) {
      off_a = o;
      alen = l;
      found = 1;
    }
    o += l;
  }
  if (found == 0) {
    return -1;
  }
  if (recbuf[off_a + 9] != 0u) {
    ntf_data_log("named $DATA stream; conversion refused");
    return -1;
  }
  vlen = ntf_le32(recbuf + off_a + 0x10);
  voff = ntf_le16(recbuf + off_a + 0x14);
  if (voff < NTFS_ATTR_HDR || voff > alen || vlen > alen - voff) {
    return -1;
  }

  new_len = (UINT64)vlen;
  if (off + (UINT64)len > new_len) {
    new_len = off + (UINT64)len;
  }
  clusters = (new_len + fs->cluster_size - 1u) / fs->cluster_size;
  if (clusters == 0u) {
    return -1;
  }
  alloc = clusters * fs->cluster_size;
  if (ntf_cluster_alloc(fs, clusters, &lcn) != 0) {
    ntf_data_log("no free clusters to take the file out of the record");
    return -1;
  }
  /* Zero the whole run first: the bytes between the old end and this write
   * are part of the file now and must read as zeros, not as whatever the
   * clusters held before. */
  cb = (UINT8 *)kmalloc(fs->cluster_size);
  if (cb == NULL) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    return -1;
  }
  memset(cb, 0, fs->cluster_size);
  for (i = 0u; i < clusters; i++) {
    if (ntf_write_clusters(fs, lcn + i, 1u, cb) != 0) {
      kfree(cb);
      (void)ntf_cluster_free(fs, lcn, clusters);
      return -1;
    }
  }
  kfree(cb);
  run.lcn = lcn;
  run.vcn = 0u;
  run.count = clusters;
  run.sparse = 0u;
  if (vlen != 0u &&
      ntf_run_write(fs, &run, 1u, 0u, recbuf + off_a + voff, vlen) != 0) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    ntf_data_log("could not move the resident value into clusters");
    return -1;
  }
  if (ntf_run_write(fs, &run, 1u, off, buf, len) != 0) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    ntf_data_log("write into the new clusters failed");
    return -1;
  }

  /* Non-resident $DATA: same type/flags/id, the runlist in place of the value.
   * The attribute is shorter than the resident one it replaces, so the rest of
   * the record moves up and the record stays contiguous. */
  memset(na, 0, sizeof(na));
  memcpy(na, recbuf + off_a, 0x10u);
  nl = ntf_runlist_encode(na + 0x40, sizeof(na) - 0x40u, &run, 1u);
  if (nl == 0u) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    ntf_data_log("runlist for the converted file does not fit an attribute");
    return -1;
  }
  nattr = ntf_rec_align8(0x40u + nl);
  na[8] = 1u;                        /* non-resident */
  ntf_st16(na + 0x0A, 0u);           /* no name */
  ntf_st32(na + 4, nattr);
  ntf_st64(na + 0x10, 0u);           /* starting VCN */
  ntf_st64(na + 0x18, clusters - 1u);/* last VCN */
  ntf_st16(na + 0x20, 0x40u);        /* runlist offset */
  ntf_st16(na + 0x22, 0u);           /* no compression unit */
  ntf_st64(na + 0x28, alloc);        /* allocated size */
  ntf_st64(na + 0x30, new_len);      /* data size */
  ntf_st64(na + 0x38, new_len);      /* initialised size */

  tail = used - (off_a + alen);
  if (off_a + nattr + tail + 8u > NTFS_RECORD_SIZE) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    ntf_data_log("no room in the record for a non-resident $DATA");
    return -1;
  }
  memset(out, 0, sizeof(out));
  memcpy(out, recbuf, off_a);
  memcpy(out + off_a, na, nattr);
  memcpy(out + off_a + nattr, recbuf + off_a + alen, tail);
  ntf_st32(out + 0x18, used - alen + nattr);
  if (ntfs_record_write(fs, rec, out) != 0) {
    (void)ntf_cluster_free(fs, lcn, clusters);
    ntf_data_log("record refused the converted $DATA");
    return -1;
  }
  {
    int rc = ntfs_size_sync(fs, rec, alloc, new_len);

    if (rc < 0) {
      ntf_data_log("file name size update refused");
      return -1;
    }
    if (rc > 0) {
      ntf_data_log("parent index size left stale");
    }
  }
  return 0;
}

/* Empty a file in place and hand its clusters back.
 *
 * open(O_TRUNC) on an NTFS volume had no truncate hook to call
 * (fs/ntfs/vfs_ntfs.c never set vfs_fs_t.trunc), so the kernel fell back to
 * "unlink the entry, create a new file" (kernel/trap.c, sys_fs_open). That
 * fallback takes the file away before it knows whether the create can follow:
 * a create that fails leaves nothing where the data was, a second open handle
 * on the old record now names a freed MFT entry, and the "same" file comes
 * back as a different inode with a different timestamp.
 *
 * The entry, its name, its record number and its attributes stay. Only the
 * $DATA stream is emptied: every cluster of a non-resident stream is given
 * back, and the record is left holding an empty *resident* $DATA - a
 * non-resident attribute with a zero-length runlist cannot be loaded at all
 * (ntf_attr_runs() refuses n == 0), which would leave the file unreadable and
 * unwritable. The order is record first, clusters second: a crash in between
 * leaks clusters, while freeing first would leave the record naming clusters
 * the bitmap has already handed to somebody else.
 *
 * Both size copies ($FILE_NAME in the record, the entry in the parent index)
 * are lowered as well; ntfs_size_sync() deliberately only grows, so this path
 * goes through ntfs_size_set(). */
int ntfs_data_truncate(ntfs_fs_t *fs, UINT32 rec) {
  UINT8       recbuf[NTFS_RECORD_SIZE];
  UINT8       out[NTFS_RECORD_SIZE];
  UINT8       na[0x40u];
  ntfs_attr_t at;
  UINT32      off_a = 0u;
  UINT32      alen = 0u;
  UINT32      used;
  UINT32      tail;
  UINT32      nattr;
  UINT32      o;
  UINT32      i;
  int         found = 0;
  int         released = 0;
  int         rc;

  if (fs == NULL) {
    return -1;
  }
  if (ntfs_record_read(fs, rec, recbuf) != 0) {
    return -1;
  }
  /* A directory has no data stream to empty; its $INDEX_ROOT is the content.
   * Zeroing anything here would destroy the listing. */
  if ((ntf_le16(recbuf + 0x16) & NTFS_REC_DIR) != 0u) {
    ntf_trunc_log("a directory has no data stream to empty");
    return -1;
  }
  used = ntf_le32(recbuf + 0x18);
  o = ntf_rec_attr_off(recbuf);
  while (o + NTFS_ATTR_HDR <= used) {
    UINT32 t = ntf_le32(recbuf + o);
    UINT32 l = ntf_le32(recbuf + o + 4);

    if (t == NTFS_AT_END || l < NTFS_ATTR_HDR) {
      break;
    }
    /* Changing the attribute's length moves every attribute after it, and an
     * attribute list holds those offsets. Nothing here writes one, but a
     * record from Windows can, and editing under a stale list is corruption. */
    if (t == NTFS_AT_ATTRIBUTE_LIST) {
      ntf_trunc_log("record has an attribute list");
      return -1;
    }
    if (t == NTFS_AT_DATA && recbuf[o + 9] == 0u &&
        found == 0) {
      off_a = o;
      alen = l;
      found = 1;
    }
    o += l;
  }
  if (found == 0 || alen < NTFS_ATTR_HDR) {
    return -1;
  }
  /* Emptying the stream writes a new runlist and a new allocated size for
   * units this driver can read but not produce - the file would end up with a
   * layout nothing matches, which is the corruption the read path refuses. */
  if (recbuf[off_a + 8] != 0u &&
      ntf_data_unwritable(ntf_le16(recbuf + off_a + 0x0C), rec) != 0) {
    return -1;
  }
  if (recbuf[off_a + 8] == 0u) {
    /* Resident: the value is inside the record, so dropping it is a field
     * write. The bytes are zeroed too - they would otherwise sit in the
     * record's slack and show up in a freed-and-reused MFT entry. */
    UINT32 vlen = ntf_le32(recbuf + off_a + 0x10);
    UINT32 voff = ntf_le16(recbuf + off_a + 0x14);

    if (voff < NTFS_ATTR_HDR || voff > alen || vlen > alen - voff) {
      return -1;
    }
    ntf_st32(recbuf + off_a + 0x10, 0u);
    if (vlen != 0u) {
      memset(recbuf + off_a + voff, 0, vlen);
    }
    if (ntfs_record_write(fs, rec, recbuf) != 0) {
      return -1;
    }
  } else {
    if (ntfs_attr_load(fs, rec, NTFS_AT_DATA, &at) != 0 ||
        at.non_resident == 0u) {
      kfree(at.value);
      return -1;
    }
    memset(na, 0, sizeof(na));
    memcpy(na, recbuf + off_a, 0x10u);  /* type, flags and attribute id */
    na[8] = 0u;                         /* resident again */
    ntf_st16(na + 0x0A, 0u);            /* no name */
    nattr = NTFS_ATTR_HDR;              /* header only: the value is empty */
    ntf_st32(na + 4, nattr);
    ntf_st32(na + 0x10, 0u);            /* value length */
    ntf_st16(na + 0x14, (UINT16)nattr); /* value starts right after the header */
    tail = used - (off_a + alen);
    memset(out, 0, sizeof(out));
    memcpy(out, recbuf, off_a);
    memcpy(out + off_a, na, nattr);
    memcpy(out + off_a + nattr, recbuf + off_a + alen, tail);
    ntf_st32(out + 0x18, used - alen + nattr);
    if (ntfs_record_write(fs, rec, out) != 0) {
      kfree(at.value);
      ntf_data_log("record refused the empty $DATA");
      return -1;
    }
    for (i = 0u; i < at.n_runs; i++) {
      if (at.runs[i].sparse == 0u && at.runs[i].count != 0u) {
        if (ntf_cluster_free(fs, at.runs[i].lcn, at.runs[i].count) != 0) {
          released = -1; /* the record is already empty; a leak, not a lie */
        }
      }
    }
    kfree(at.value);
    if (released != 0) {
      ntf_data_log("some clusters of the emptied file could not be freed");
    }
  }
  rc = ntfs_size_set(fs, rec, 0u, 0u);
  if (rc < 0) {
    ntf_data_log("file name size update refused");
    return -1;
  }
  if (rc > 0) {
    ntf_data_log("parent index size left stale");
  }
  return 0;
}

int ntfs_data_write(ntfs_fs_t *fs, UINT32 rec, UINT64 off, const void *buf,
                    UINT32 len) {
  ntfs_attr_t at;

  if (buf == NULL || len == 0u) {
    return -1;
  }
  if (ntfs_attr_load(fs, rec, NTFS_AT_DATA, &at) != 0) {
    return -1;
  }
  /* Writing into an encoded stream would land plain bytes where the volume
   * expects an LZNT1 unit - a file that reads back as its own compressed
   * soup - and re-encoding the unit is not something this driver can do.
   * Refuse; reading such a stream works (see ntf_data_read_lznt1). */
  if (at.non_resident != 0u && ntf_data_unwritable(at.flags, rec) != 0) {
    kfree(at.value);
    return -1;
  }
  if (!at.non_resident) {
    UINT8  rbuf[NTFS_RECORD_SIZE];
    UINT8 *a;
    UINT32 vlen, voff, alen;

    if (ntfs_record_read(fs, rec, rbuf) != 0) {
      kfree(at.value);
      return -1;
    }
    a = (UINT8 *)ntf_attr_find_raw(rbuf, NTFS_AT_DATA, 0u);
    if (a == NULL) {
      kfree(at.value);
      return -1;
    }
    vlen = ntf_le32(a + 0x10);
    voff = ntf_le16(a + 0x14);
    alen = ntf_le32(a + 4);
    if (alen < NTFS_ATTR_HDR || alen > NTFS_RECORD_SIZE ||
        voff < NTFS_ATTR_HDR || voff > alen || vlen > alen - voff) {
      kfree(at.value);
      return -1;
    }
    if ((UINT64)off + len > (UINT64)(alen - voff)) {
      /* Past the room reserved in the record for this value, so it cannot be
       * grown in place: the file has to become non-resident, which is what
       * every other NTFS writer does the moment the value outgrows its record.
       * This used to answer -1 and stop the file growing for good - a file
       * created with 700 bytes could never reach 701. */
      kfree(at.value);
      return ntf_data_promote(fs, rec, off, buf, len) == 0 ? (int)len : -1;
    }
    if (off > vlen) {
      /* A write that jumps past the current end creates a hole.  The record
       * slack between the old end and the write still holds whatever the
       * previous contents of this MFT entry were, so leaving it in place would
       * make the hole read as that stale data the moment the write grew the
       * value past it. */
      memset(a + voff + vlen, 0, (UINTN)(off - vlen));
    }
    memcpy(a + voff + off, buf, len);
    if (off + len > vlen) {
      ntf_st32(a + 0x10, (UINT32)(off + len));
      vlen = (UINT32)(off + len);
    }
    /* The bytes changed, so the file's times change with them - including a
     * write that leaves the length alone (the size-only path below would not
     * notice one). */
    ntf_record_stamp(rbuf, ntf_now_filetime(), 0);
    if (ntfs_record_write(fs, rec, rbuf) != 0) {
      kfree(at.value);
      return -1;
    }
    kfree(at.value);
    /* The same size also lives in the record's $FILE_NAME and in the parent's
     * index entry; a listing answers from those copies, so a file that grew
     * from 10 to 300 bytes still reported 10 there. */
    {
      int rc = ntfs_size_sync(fs, rec, vlen, vlen);

      if (rc < 0) {
        ntf_data_log("file name size update refused");
        return -1;
      }
      if (rc > 0) {
        ntf_data_log("parent index size left stale");
      }
    }
    return (int)len;
  }
  /* A hole owns no cluster, so nothing on the volume is there to overwrite and
   * `ntf_run_write` refuses a sparse run: every write that touched a hole
   * failed. Back the covered holes with zeroed clusters first, then let the
   * ordinary write (or the append past the layout) run against a runlist that
   * is real where the bytes go. */
  {
    UINT64 lo = off / fs->cluster_size;
    UINT64 hi = (off + (UINT64)len + fs->cluster_size - 1u) / fs->cluster_size;
    UINT64 c = 0u;
    UINT32 i;
    int    hole = 0;

    for (i = 0u; i < at.n_runs; i++) {
      UINT64 s = c;
      UINT64 e = c + at.runs[i].count;

      c = e;
      if (at.runs[i].sparse != 0u && e > lo && s < hi) {
        hole = 1;
        break;
      }
    }
    if (hole != 0) {
      if (ntf_data_fill_holes(fs, rec, off, len, &at) != 0) {
        kfree(at.value);
        return -1;
      }
      kfree(at.value);
      if (ntfs_attr_load(fs, rec, NTFS_AT_DATA, &at) != 0) {
        return -1;
      }
    }
  }
  /* A write that lands past the current end leaves a hole behind it.  Part of
   * that hole can sit in clusters the file already owns (a preallocated tail
   * or a file whose data_size was lowered while its allocation stayed), where
   * the bytes on disk are whatever was there before.  Zero that range before
   * publishing the write so a reader sees zeros, not stale cluster contents. */
  {
    UINT64 span = 0u;
    UINT32 ri;

    for (ri = 0u; ri < at.n_runs; ri++) {
      span += (UINT64)at.runs[ri].count * fs->cluster_size;
    }
    if (off > at.data_size) {
      UINT64 zend = (off < span) ? off : span;

      if (zend > at.data_size &&
          ntf_zero_gap(fs, at.runs, at.n_runs, at.data_size,
                       zend - at.data_size) != 0) {
        kfree(at.value);
        return -1;
      }
    }
    /* The same argument one field down, and the reason the write half needs it
     * now that the read half honours 0x38: a volume written by Windows can
     * carry a tail between the valid data length and data_size that holds
     * whatever the clusters held before (SetFileValidData, a resumed download,
     * a stream resized lazily). A write that lands past the valid length and
     * then grows 0x38 over that range would publish the stale bytes as file
     * content. Zero the range being initialised, up to the write itself and
     * never past data_size, before the bytes go down. */
    if (at.init_size < at.data_size) {
      UINT64 zend = (off < span) ? off : span;

      if (zend > at.data_size) {
        zend = at.data_size;
      }
      if (zend > at.init_size &&
          ntf_zero_gap(fs, at.runs, at.n_runs, at.init_size,
                       zend - at.init_size) != 0) {
        kfree(at.value);
        return -1;
      }
    }
  }
  if (off + len > at.alloc_size) {
    /* Past the last allocated cluster: claim more and record them. */
    if (ntf_data_extend(fs, rec, off, buf, len, &at) != 0) {
      kfree(at.value);
      return -1;
    }
  } else if (ntf_run_write(fs, at.runs, at.n_runs, off, buf, len) != 0) {
    kfree(at.value);
    return -1;
  }
  kfree(at.value);
  /* The bytes are on disk; the sizes in the attribute header are not. A
   * reader (this driver, or Windows after a dual-boot) trusts $DATA's
   * data_size, so without this a non-resident write is invisible past the
   * old length and the file appears truncated. Grow data_size and the
   * initialised size together - nothing here writes sparse tails. */
  if (off + len > 0u) {
    UINT8  rbuf[NTFS_RECORD_SIZE];
    UINT8 *a;
    UINT64 end = off + len;
    int    grow = 0;

    /* A record that cannot be re-read or re-written means the length was not
     * recorded. That used to fall through to `return len`: the write looked
     * successful while the file stayed at its old size and everything past it
     * was invisible - the data was on disk and nobody could read it. */
    if (ntfs_record_read(fs, rec, rbuf) != 0) {
      ntf_data_log("record unreadable after the write");
      return -1;
    }
    a = (UINT8 *)ntf_attr_find_raw(rbuf, NTFS_AT_DATA, 0u);
    if (a == NULL || a[0x08] == 0u) {
      ntf_data_log("$DATA attribute vanished after the write");
      return -1;
    }
    if (end > ntf_le64(a + 0x30)) {
      ntf_st64(a + 0x30, end);
      grow = 1;
    }
    if (end > ntf_le64(a + 0x38)) {
      ntf_st64(a + 0x38, end);
      grow = 1;
    }
    /* A write is a modification even when it did not make the file longer: an
     * in-place overwrite of the same length would otherwise keep the creation
     * date as its modification date on the medium forever. */
    {
      UINT64 now = ntf_now_filetime();

      if (now != 0u) {
        ntf_record_stamp(rbuf, now, 0);
        grow = 1;
      }
    }
    if (grow && ntfs_record_write(fs, rec, rbuf) != 0) {
      ntf_data_log("size update refused by the disk");
      return -1;
    }
    /* $DATA is the size every read here uses, but a listing reads the copies
     * in $FILE_NAME and in the parent's index entry, and both still said what
     * the file was when it was created (Windows listed it as 0 bytes). */
    {
      int rc = ntfs_size_sync(fs, rec, ntf_le64(a + 0x28),
                              ntf_le64(a + 0x30));

      if (rc < 0) {
        ntf_data_log("file name and index size update refused");
        return -1;
      }
      if (rc > 0) {
        ntf_data_log("parent index size left stale");
      }
    }
  }
  return (int)len;
}

/* ---- bitmap ---------------------------------------------------------- */

static int ntf_bmp_get(ntfs_fs_t *fs, UINT64 bit) {
  UINT8 b;

  if (bit >= fs->cluster_count) {
    return 1;
  }
  if (ntf_run_read(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return 1;
  }
  return (b >> (bit % 8u)) & 1;
}

static int ntf_bmp_set(ntfs_fs_t *fs, UINT64 bit, int used) {
  UINT8 b;

  if (bit >= fs->cluster_count) {
    return -1;
  }
  if (ntf_run_read(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u) != 0) {
    return -1;
  }
  if (used) {
    b = (UINT8)(b | (1u << (bit % 8u)));
  } else {
    b = (UINT8)(b & ~(1u << (bit % 8u)));
  }
  return ntf_run_write(fs, fs->bmp_runs, fs->bmp_n_runs, bit / 8u, &b, 1u);
}

/* One line per failure, capped: a disk that stops accepting writes would
 * otherwise print this on every allocation attempt. */
static void ntf_alloc_log(void) {
  static UINT32 reported;

  if (reported < 8u) {
    reported++;
    kputs("[NTFS] cluster bitmap write failed; allocation rolled back\n");
  }
}

int ntf_cluster_alloc(ntfs_fs_t *fs, UINT64 count, UINT64 *lcn_out) {
  UINT64 start = 0u;
  UINT64 run = 0u;
  UINT64 i;

  if (count == 0u || lcn_out == NULL) {
    return -1;
  }
  for (i = 0u; i < fs->cluster_count; i++) {
    if (ntf_bmp_get(fs, i) == 0) {
      if (run == 0u) {
        start = i;
      }
      run++;
      if (run == count) {
        UINT64 k;
        for (k = 0u; k < count; k++) {
          if (ntf_bmp_set(fs, start + k, 1) != 0) {
            /* Roll back the bits already claimed. A bitmap write that fails
             * half way left the leading clusters of the run marked in use with
             * no attribute owning them: the allocation reported failure, the
             * caller retried, and the volume had permanently lost that much
             * space (only chkdsk got it back). */
            UINT64 j;

            for (j = 0u; j < k; j++) {
              (void)ntf_bmp_set(fs, start + j, 0);
            }
            ntf_alloc_log();
            return -1;
          }
        }
        *lcn_out = start;
        return 0;
      }
    } else {
      run = 0u;
    }
  }
  return -1;
}

int ntf_cluster_free(ntfs_fs_t *fs, UINT64 lcn, UINT64 count) {
  UINT64 i;

  for (i = 0u; i < count; i++) {
    if (ntf_bmp_set(fs, lcn + i, 0) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Read one MFT record using only the boot sector's MFT LCN. This is the
 * bootstrap step: record 0 describes where the rest of the MFT lives. */
static int ntf_boot_record(ntfs_fs_t *fs, UINT32 rec, UINT8 *buf) {
  UINT64 sector = fs->mft_lcn * fs->sectors_per_cluster +
                  (UINT64)rec * (fs->mft_record_size / NTFS_SECTOR_SIZE);

  if (blkdev_read(fs->dev, sector, fs->mft_record_size / NTFS_SECTOR_SIZE,
                  buf) != 0 || memcmp(buf, "FILE", 4) != 0) {
    return -1;
  }
  if (ntf_fixup_read(buf, fs->mft_record_size) != 0) {
    return -1;
  }
  return 0;
}

static int ntf_runs_from_record(ntfs_fs_t *fs, const UINT8 *buf, UINT32 type,
                                ntfs_run_t *runs, UINT32 *n_out,
                                UINT64 *data_size) {
  UINT32 off = ntf_rec_attr_off(buf);
  UINT32 used = ntf_le32(buf + 0x18);
  UINT64 alloc_size;

  while (off + NTFS_ATTR_HDR <= used) {
    const UINT8 *a = buf + off;
    UINT32 t = ntf_le32(a);
    UINT32 len = ntf_le32(a + 4);
    if (t == NTFS_AT_END || len < NTFS_ATTR_HDR) {
      break;
    }
    if (t == type && a[8] != 0u && a[9] == 0u) {
      return ntf_attr_runs(fs, a, runs, NTFS_MAX_RUNS, n_out, data_size,
                           &alloc_size);
    }
    off += len;
  }
  return -1;
}

/* Read $MFT/$Bitmap runs after the boot sector gave their LCNs. */
static int ntf_load_system_runs(ntfs_fs_t *fs) {
  UINT8  buf[NTFS_RECORD_SIZE];
  UINT64 alloc_size;

  if (ntf_boot_record(fs, 0u, buf) != 0) {
    return -1;
  }
  if (ntf_runs_from_record(fs, buf, NTFS_AT_DATA, fs->mft_runs,
                           &fs->mft_n_runs, &fs->mft_bytes) != 0) {
    return -1;
  }
  (void)alloc_size;

  if (ntfs_record_read(fs, 6u, buf) != 0) {
    return -1;
  }
  if (ntf_runs_from_record(fs, buf, NTFS_AT_DATA, fs->bmp_runs,
                           &fs->bmp_n_runs, &fs->bmp_bytes) != 0) {
    return -1;
  }
  return 0;
}

static int ntf_pow2(UINT32 v) { return v != 0u && (v & (v - 1u)) == 0u; }

int ntf_geometry(const UINT8 *sb, ntfs_geom_t *out, const char **why) {
  static ntfs_geom_t scratch;
  ntfs_geom_t *g = (out != NULL) ? out : &scratch;
  UINT32 bps;
  UINT32 spc;
  INT32  rec_byte;
  INT32  idx_byte;
  UINT32 rec;
  UINT32 idx;

  if (why != NULL) {
    *why = "";
  }
  if (sb == NULL) {
    return 0;
  }
  bps = ntf_le16(sb + 0x0B);
  spc = sb[0x0D];
  /* blkdev addresses in 512-byte units and so does every offset computed below,
   * which is why a 4Kn volume (bps 4096) stays out of reach even though its
   * signature says NTFS. That is a scope limit, not a corruption, and the
   * reason string says which it is by naming the field. */
  if (bps != NTFS_SECTOR_SIZE) {
    if (why != NULL) {
      *why = "sector size";
    }
    return 0;
  }
  if (!ntf_pow2(spc) || bps * spc > NTFS_MAX_CLUSTER) {
    if (why != NULL) {
      *why = "cluster size";
    }
    return 0;
  }
  /* Nothing is written to `out` until every field has passed: mount() copies
   * the whole struct into the session, and a refusal that left half of it
   * behind described a volume that does not exist. */
  /* "Clusters per record": negative means 1 << -n bytes, positive means n
   * clusters. The shift count is bounded before it is applied - -64 from a
   * corrupt byte asked for a shift by 64 of a 32-bit value, and the hardware
   * answers 1 << 0 for that, so the volume was refused for a reason that had
   * nothing to do with what was on the disk. Bounding it makes the refusal
   * say "MFT record size" for a record size byte that is out of range. */
  rec_byte = (INT32)(INT8)sb[0x40];
  idx_byte = (INT32)(INT8)sb[0x44];
  if (rec_byte < 0) {
    if (rec_byte < -16) {
      if (why != NULL) {
        *why = "MFT record size";
      }
      return 0;
    }
    rec = 1u << (UINT32)(-rec_byte);
  } else {
    rec = (UINT32)rec_byte * (bps * spc);
  }
  if (rec != NTFS_RECORD_SIZE) {
    if (why != NULL) {
      *why = "MFT record size";
    }
    return 0;
  }
  if (idx_byte < 0) {
    if (idx_byte < -16) {
      if (why != NULL) {
        *why = "index record size";
      }
      return 0;
    }
    idx = 1u << (UINT32)(-idx_byte);
  } else {
    idx = (UINT32)idx_byte * (bps * spc);
  }
  if (!ntf_pow2(idx) || idx < NTFS_RECORD_SIZE || idx > 65536u) {
    if (why != NULL) {
      *why = "index record size";
    }
    return 0;
  }
  g->bytes_per_sector = bps;
  g->sectors_per_cluster = spc;
  g->cluster_size = bps * spc;
  g->mft_record_size = rec;
  g->index_record_size = idx;
  return 1;
}

/* Detection, not admission: this answers "is the volume NTFS at all", and
 * mount() is where a geometry this driver cannot address is refused with the
 * field that was wrong. Keeping the two apart is deliberate - returning 0 here
 * for a 4Kn volume would turn "NTFS with unsupported sectors" into "unknown
 * filesystem", which is a worse answer than the one mount() can give. */
int ntfs_probe(blkdev_t *dev) {
  UINT8 sb[512];
  UINT16 bps;
  UINT8  spc;

  if (dev == NULL || blkdev_read(dev, 0u, 1u, sb) != 0) {
    return 0;
  }
  if (memcmp(sb + 3, "NTFS    ", 8) != 0 || sb[510] != 0x55u ||
      sb[511] != 0xAAu) {
    return 0;
  }
  bps = ntf_le16(sb + 0x0B);
  spc = sb[0x0D];
  return (bps == 512u || bps == 1024u || bps == 2048u || bps == 4096u) &&
                 spc != 0u
             ? 1
             : 0;
}

int ntfs_mount(ntfs_fs_t *fs, blkdev_t *dev) {
  UINT8  sb[512];
  ntfs_geom_t geom;
  const char *why = "";

  if (fs == NULL || dev == NULL || blkdev_read(dev, 0u, 1u, sb) != 0) {
    return -1;
  }
  if (memcmp(sb + 3, "NTFS    ", 8) != 0) {
    return -1;
  }
  if (!ntf_geometry(sb, &geom, &why)) {
    /* Name the field and the bytes it held. A corrupt or unusable geometry used
     * to be reported as "unsupported sector/cluster geometry" whether the byte
     * that was wrong was the sector size, the cluster size or a record size. */
    kputs("[NTFS] refused geometry: ");
    kputs(why);
    kputs(" (bps=");
    kputs_hex(ntf_le16(sb + 0x0B));
    kputs(" spc=");
    kputs_hex(sb[0x0D]);
    kputs(" rec=");
    kputs_hex((UINT8)sb[0x40]);
    kputs(" idx=");
    kputs_hex((UINT8)sb[0x44]);
    kputs(")\n");
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->bytes_per_sector = geom.bytes_per_sector;
  fs->sectors_per_cluster = geom.sectors_per_cluster;
  fs->cluster_size = geom.cluster_size;
  fs->mft_record_size = geom.mft_record_size;
  fs->index_record_size = geom.index_record_size;
  fs->total_sectors = ntf_le64(sb + 0x28);
  fs->mft_lcn = ntf_le64(sb + 0x30);
  fs->mftmirr_lcn = ntf_le64(sb + 0x38);
  if (fs->total_sectors == 0u || fs->mft_lcn == 0u) {
    return -1;
  }
  /* The boot sector states how large the volume is, but the medium in front of
   * us is the authority: a truncated image (a partial download, a partition
   * shrunk while NTFS still carries the old size) keeps the number it was
   * formatted with. Believing it made cluster_count - and with it the
   * allocator's bound and the free-space accounting - reach past the end of the
   * device: `df` reported a tail that no sector backs, allocation handed out
   * clusters in it, and the write then failed after the file had already been
   * created. FAT clamps to the device for the same reason; this is that rule,
   * with the claim printed so the truncation is visible instead of silent. */
  if (dev->sector_count != 0u && fs->total_sectors > dev->sector_count) {
    kputs("[NTFS] volume claims ");
    kputs_hex(fs->total_sectors);
    kputs(" sectors, device has ");
    kputs_hex(dev->sector_count);
    kputs("; using the device size\n");
    fs->total_sectors = dev->sector_count;
  }
  /* A volume of total_sectors < one cluster divides down to zero clusters, and
   * every allocation then fails with "no space" on a volume whose boot sector
   * is the thing that is wrong. */
  if (fs->total_sectors < fs->sectors_per_cluster) {
    kputs("[NTFS] refused geometry: volume smaller than one cluster\n");
    return -1;
  }
  fs->cluster_count = fs->total_sectors / fs->sectors_per_cluster;
  fs->root_record = NTFS_ROOT_RECORD;
  fs->mounted = 1u;
  if (ntf_load_system_runs(fs) != 0) {
    kputs("[NTFS] $MFT/$Bitmap runs unreadable\n");
    fs->mounted = 0u;
    return -1;
  }
  ntf_load_upcase(fs);
  kputs("[NTFS] mounted: ");
  kputs_hex(fs->cluster_count);
  kputs(" clusters of ");
  kputs_hex(fs->cluster_size);
  kputs(" bytes\n");
  return 0;
}

void ntfs_unmount(ntfs_fs_t *fs) {
  if (fs != NULL) {
    fs->mounted = 0u;
    if (fs->upcase != NULL) {
      kfree(fs->upcase);
      fs->upcase = NULL;
    }
    fs->upcase_ok = 0u;
  }
}

int ntfs_record_type(ntfs_fs_t *fs, UINT32 rec, UINT16 *mode) {
  UINT8 buf[NTFS_RECORD_SIZE];

  if (mode == NULL || ntfs_record_read(fs, rec, buf) != 0) {
    return -1;
  }
  *mode = (ntf_le16(buf + 0x16) & NTFS_REC_DIR) ? 2u : 1u;
  return 0;
}

/* Free/total bytes of the volume.
 *
 * ext4 and NovusFS answer this from a counter in their superblock. NTFS has no
 * such counter: the only record of what is free is $Bitmap, so the answer has
 * to be counted. The file manager, `df` and every "is there room for this"
 * question read it through `vfs_space_path()` -> `vfs_fs_t::statfs`, and this
 * driver never set that hook, so an NTFS volume answered "space unknown" while
 * a Windows machine on the same disk answered exactly. Counting the bitmap is
 * what Windows itself does when `$Volume`'s free-cluster hint is stale.
 *
 * The tail of the last byte past `cluster_count` is not part of the volume
 * (NTFS marks it in use so the allocator never hands it out) and is not
 * counted here. A bitmap that cannot be read returns -1: reporting "0 free"
 * would tell the user the disk is full, and a caller might delete files over
 * a read error. */
int ntfs_statfs(ntfs_fs_t *fs, UINT64 *total, UINT64 *free_bytes,
                const char **fstype) {
  UINT8  chunk[512];
  UINT64 off = 0u;
  UINT64 used = 0u;
  UINT64 free_clusters;

  if (fs == NULL || fs->mounted == 0u || fs->cluster_size == 0u ||
      fs->cluster_count == 0u || fs->bmp_n_runs == 0u) {
    return -1;
  }
  while (off < fs->cluster_count) {
    UINT64 left = fs->cluster_count - off;
    UINT32 want = (UINT32)((left + 7u) / 8u);
    UINT32 lim;
    UINT32 i;

    if (want > (UINT32)sizeof(chunk)) {
      want = (UINT32)sizeof(chunk);
    }
    if (ntf_run_read(fs, fs->bmp_runs, fs->bmp_n_runs, off / 8u, chunk,
                     want) != 0) {
      return -1;
    }
    lim = want * 8u;
    if (lim > left) {
      lim = (UINT32)left;
    }
    for (i = 0u; i < lim; i++) {
      if (((chunk[i / 8u] >> (i % 8u)) & 1u) != 0u) {
        used++;
      }
    }
    off += lim;
  }
  free_clusters = fs->cluster_count - used;
  if (total != NULL) {
    *total = fs->cluster_count * (UINT64)fs->cluster_size;
  }
  if (free_bytes != NULL) {
    *free_bytes = free_clusters * (UINT64)fs->cluster_size;
  }
  if (fstype != NULL) {
    *fstype = "ntfs";
  }
  return 0;
}

int ntfs_sync(ntfs_fs_t *fs) {
  if (fs == NULL || fs->mounted == 0u) {
    return -1;
  }
  /* No log: every record, index and $Bitmap change of this volume is a plain
   * write that the drive has only acknowledged into its write-back cache.
   * Dropping `dirty` here without flushing told vfs_write_file the save was
   * durable when a power cut still took the record, the index entry and the
   * bitmap bit away - the file came back missing or with its blocks free for
   * the next allocation. The flag stays set when the flush fails so a caller
   * can see the volume as still unwritten. */
  if (blkdev_flush(fs->dev) != 0) {
    return -1;
  }
  fs->dirty = 0u;
  return 0;
}




