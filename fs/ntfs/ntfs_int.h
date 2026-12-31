/**
 * Novus OS - internal NTFS helpers shared by the driver files.
 */

#ifndef NOVUS_NTFS_INT_H
#define NOVUS_NTFS_INT_H

#include "ntfs.h"

#define NTFS_USA_OFF 0x30u
#define NTFS_ATTR_HDR 0x18u
#define NTFS_UPCASE_RECORD 10u
#define NTF_UPCASE_ENTRIES 65536u
#define NTF_UPCASE_BYTES  (NTF_UPCASE_ENTRIES * 2u) /* 128 KiB, the $UpCase file */

static inline UINT16 ntf_le16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static inline UINT32 ntf_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static inline UINT64 ntf_le64(const UINT8 *p) {
  return (UINT64)ntf_le32(p) | ((UINT64)ntf_le32(p + 4) << 32);
}

static inline void ntf_st16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)(v >> 8);
}

static inline void ntf_st32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static inline void ntf_st64(UINT8 *p, UINT64 v) {
  ntf_st32(p, (UINT32)(v & 0xFFFFFFFFu));
  ntf_st32(p + 4, (UINT32)(v >> 32));
}

/* Raw volume transfer. */
int ntf_read_clusters(ntfs_fs_t *fs, UINT64 lcn, UINT64 count, void *buf);int ntf_write_clusters(ntfs_fs_t *fs, UINT64 lcn, UINT64 count,
                       const void *buf);

/* Record helpers. */
void   ntf_fixup_encode(UINT8 *rec, UINT32 size);
UINT32 ntf_rec_attr_off(const UINT8 *rec);
UINT32 ntf_attr_size(const UINT8 *a);
int    ntf_attr_runs(ntfs_fs_t *fs, const UINT8 *a, ntfs_run_t *runs,
                     UINT32 max, UINT32 *n_out, UINT64 *data_size,
                     UINT64 *alloc_size);
int    ntf_run_read(ntfs_fs_t *fs, const ntfs_run_t *runs, UINT32 n_runs,
                    UINT64 off, void *buf, UINT32 len);
int    ntf_run_write(ntfs_fs_t *fs, const ntfs_run_t *runs, UINT32 n_runs,
                     UINT64 off, const void *buf, UINT32 len);

/* Bitmap allocation. */
int ntf_cluster_alloc(ntfs_fs_t *fs, UINT64 count, UINT64 *lcn_out);
int ntf_cluster_free(ntfs_fs_t *fs, UINT64 lcn, UINT64 count);
UINT32 ntf_record_from_ref(UINT64 ref);
UINT64 ntf_ref_make(UINT32 rec, UINT16 seq);

/* Uppercase mapping for one code point when $UpCase is not available (or has
 * no entry for it): ASCII, Latin-1, Greek and Cyrillic, exactly the table the
 * formatter writes, so a name compares the same before and after a mount. */
UINT32 ntf_upcase_fallback(UINT32 cp);

/* Directory index iteration. `cb` returns 1 to stop. */
typedef int (*ntf_index_cb_t)(void *arg, UINT32 rec, const char *name,
                             UINT8 is_dir, UINT64 size);
int ntf_index_walk(ntfs_fs_t *fs, UINT32 dir, ntf_index_cb_t cb, void *arg);

/* UTF-8 name -> NTFS UTF-16LE. Truncates on a character boundary; `cap` is
 * the byte capacity of `out`. Shared with the formatter so a name that was
 * written through one path reads back through the other. */
void ntf_name_to_u16(const char *name, UINT8 *out, UINT32 *len_out,
                     UINT32 cap);

/* Build one MFT record from scratch. */
int ntf_record_build(ntfs_fs_t *fs, UINT32 rec, UINT16 flags,
                     const char *name, UINT32 parent, UINT8 is_dir,
                     const UINT8 *data, UINT32 data_len);
int ntf_index_add(ntfs_fs_t *fs, UINT32 dir, UINT32 rec, const char *name,
                  UINT8 is_dir, UINT64 size);
int ntf_index_remove(ntfs_fs_t *fs, UINT32 dir, const char *name);

/* After a data write, carry the new size into the places that repeat it: the
 * record's own unnamed $FILE_NAME and the copy in the parent's index entry.
 * 0 = recorded, 1 = parent index left stale (tree has more than one record;
 * the caller only warns), -1 = write failed. */
int ntfs_size_sync(ntfs_fs_t *fs, UINT32 rec, UINT64 alloc, UINT64 real);

/* The same two copies, allowed to move down. Only truncate uses it: a file
 * being emptied has to stop reporting the size it had before. */
int ntfs_size_set(ntfs_fs_t *fs, UINT32 rec, UINT64 alloc, UINT64 real);

/* Wall clock for the record timestamps. kernel/rtc.c exports rtc_unix(), and
 * the host tests link their own definition, so the reference is weak here: a
 * build with no clock leaves the record's times as they were instead of
 * stamping them with 1970 (or, worse, writing 1601-01-01 over a real date). */
extern UINT64 rtc_unix(void) __attribute__((weak));

/* NTFS times are FILETIME: 100-ns ticks since 1601-01-01 UTC. */
#define NTF_FILETIME_EPOCH 116444736000000000ull
#define NTF_FILETIME_TICKS 10000000ull

static inline UINT64 ntf_now_filetime(void) {
  UINT64 (*clock_fn)(void) = rtc_unix;
  UINT64 unix_s;

  if (clock_fn == (UINT64 (*)(void))0) {
    return 0u;
  }
  /* A clock that has not been set answers 0 (the RTC read failed or no RTC is
   * present). That is "no time", not 1970: stamping it would write a
   * confidently wrong date over a real one, so it is reported as absent. */
  unix_s = clock_fn();
  if (unix_s == 0u) {
    return 0u;
  }
  return unix_s * NTF_FILETIME_TICKS + NTF_FILETIME_EPOCH;
}

/* Write `now` into a record's $STANDARD_INFORMATION and $FILE_NAME values.
 * `birth` also moves the creation/access times, which only a freshly built
 * record should do; every later change only touches modified / MFT-changed.
 * A record with no clock (`now == 0`) is left alone. */
void ntf_record_stamp(UINT8 *rec, UINT64 now, int birth);

/* A name was added to `dir` or removed from it: move the directory's own
 * modified / MFT-changed times, the way an index update on NTFS does. Returns
 * 0 when the record was rewritten or there is no clock to write, -1 on I/O. */
int ntf_dir_touch(ntfs_fs_t *fs, UINT32 dir);

/* Format helpers. */
int ntf_write_boot(ntfs_fs_t *fs, blkdev_t *dev, UINT64 bytes);

#endif /* NOVUS_NTFS_INT_H */
