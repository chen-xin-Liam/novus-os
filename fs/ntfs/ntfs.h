/**
 * Novus OS - NTFS driver (M13).
 *
 * The installer can create an NTFS system partition and the kernel can use
 * it as the root. Scope is deliberately the subset the OS itself writes:
 * uncompressed, unencrypted, 512-byte sectors, 4 KiB clusters, 1 KiB MFT
 * records, resident and non-resident unnamed data, and directory indexes.
 *
 * The on-disk structures are read byte by byte; packed C structs are used
 * only for the fixed boot sector, where the layout is part of the format.
 */

#ifndef NOVUS_NTFS_H
#define NOVUS_NTFS_H

#include "kernel.h"
#include "novus/block.h"

#define NTFS_SECTOR_SIZE   512u
#define NTFS_CLUSTER_SIZE  4096u
#define NTFS_RECORD_SIZE   1024u
#define NTFS_NAME_MAX      255u
/* A name of NTFS_NAME_MAX UTF-16 units is at most this many UTF-8 bytes:
 * one unit is 3 bytes, and a surrogate pair (2 units) encodes to 4. */
#define NTFS_NAME_UTF8_MAX (NTFS_NAME_MAX * 3u + 1u)
#define NTFS_MAX_RUNS      64u
#define NTFS_ROOT_RECORD   5u
#define NTFS_FIRST_USER_RECORD 24u

/* Attribute types. */
#define NTFS_AT_STANDARD_INFO 0x10u
#define NTFS_AT_ATTRIBUTE_LIST 0x20u
#define NTFS_AT_FILE_NAME     0x30u
#define NTFS_AT_DATA          0x80u
#define NTFS_AT_INDEX_ROOT    0x90u
#define NTFS_AT_INDEX_ALLOC   0xA0u
#define NTFS_AT_BITMAP        0xB0u
#define NTFS_AT_END           0xFFFFFFFFu

/* MFT record flags. */
#define NTFS_REC_IN_USE 0x0001u
#define NTFS_REC_DIR    0x0002u

/* Index entry flags. */
#define NTFS_IDX_HAS_CHILD 0x0001u
#define NTFS_IDX_LAST      0x0002u

typedef struct {
  UINT64 lcn;   /* first cluster, 0 when sparse */
  UINT64 vcn;   /* first virtual cluster */
  UINT64 count; /* clusters */
  UINT8  sparse;
} ntfs_run_t;

/* Attribute flags ($DATA). The two that change what the bytes on the medium
 * mean: 0x0001 marks an LZNT1-compressed stream (each 16-cluster unit is an
 * LZNT1 stream, the last one possibly padded), 0x4000 marks an EFS-encrypted
 * one. 0x8000 (sparse) is a layout hint this driver does honour. */
#define NTFS_ATTR_F_COMPRESSED 0x0001u
#define NTFS_ATTR_F_ENCRYPTED  0x4000u
#define NTFS_ATTR_F_SPARSE     0x8000u

typedef struct {
  UINT32 type;
  UINT8  non_resident;
  UINT16 flags;      /* header bytes 0x0C..0x0D, see NTFS_ATTR_F_* */
  /* Non-resident only: the compression unit exponent (header 0x1A), i.e. the
   * unit is 1 << comp_exp clusters. 0 when the record does not carry one, in
   * which case the LZNT1 read path uses Windows' 4 (sixteen 4 KiB clusters). */
  UINT16 comp_exp;
  UINT8 *value;      /* resident value, or a runlist-decoded buffer */
  UINT32 value_len;
  UINT64 data_size;  /* non-resident */
  UINT64 alloc_size; /* non-resident */
  /* Non-resident only: the valid data length (header 0x38). The bytes between
   * it and data_size belong to the file but were never written, so they read
   * as zeros. Equal to data_size on everything this driver writes. */
  UINT64 init_size;
  ntfs_run_t runs[NTFS_MAX_RUNS];
  UINT32 n_runs;
} ntfs_attr_t;

typedef struct {
  blkdev_t *dev;
  UINT32    bytes_per_sector;
  UINT32    sectors_per_cluster;
  UINT32    cluster_size;
  UINT32    mft_record_size;
  UINT32    index_record_size;
  UINT64    total_sectors;
  UINT64    mft_lcn;
  UINT64    mftmirr_lcn;
  UINT64    cluster_count;
  UINT32    root_record;
  UINT8     mounted;
  UINT8     dirty;

  /* $MFT data runs, cached at mount. */
  ntfs_run_t mft_runs[NTFS_MAX_RUNS];
  UINT32     mft_n_runs;
  UINT64     mft_bytes;

  /* $Bitmap data runs, cached at mount. */
  ntfs_run_t bmp_runs[NTFS_MAX_RUNS];
  UINT32     bmp_n_runs;
  UINT64     bmp_bytes;

  /* $UpCase, the 65536-entry map every NTFS name comparison goes through,
   * loaded at mount (128 KiB). NULL when the volume has no readable table;
   * comparisons then fall back to the ASCII/Latin-1/Greek/Cyrillic fold the
   * formatter writes, so the driver still behaves like the volume it made. */
  UINT16    *upcase;
  UINT8      upcase_ok;
} ntfs_fs_t;

/* Volume geometry, and the single gate the mount path goes through.
 *
 * Every offset in this driver is derived from these five numbers, and the boot
 * sector they come from is untrusted input. Three shapes used to get past the
 * old checks: a "sectors per cluster" that is not a power of two (NTFS requires
 * one) - the volume mounted and every cluster offset became 512*3, so reads
 * returned the wrong bytes with no error; a negative "clusters per record" byte
 * below -12, where `1u << n` shifted a 32-bit value by 32 or more, which is
 * undefined in C; and an index record size that is not a power of two, which no
 * formatter writes and which makes the record stride straddle two records.
 */
#define NTFS_MAX_CLUSTER 65536u /* 128 sectors of 512: the largest NTFS cluster */
typedef struct {
  UINT32 bytes_per_sector;
  UINT32 sectors_per_cluster;
  UINT32 cluster_size;
  UINT32 mft_record_size;
  UINT32 index_record_size;
} ntfs_geom_t;

/* 1 when the boot sector describes a volume this driver can address, 0 when it
 * does not. `why` receives a static reason ("sector size", "cluster size", ...)
 * so the refusal names the field that was wrong instead of "bad geometry". */
int ntf_geometry(const UINT8 *boot, ntfs_geom_t *out, const char **why);

/* API --------------------------------------------------------------- */

int  ntfs_probe(blkdev_t *dev);
int  ntfs_mount(ntfs_fs_t *fs, blkdev_t *dev);
void ntfs_unmount(ntfs_fs_t *fs);
int  ntfs_format(ntfs_fs_t *fs, blkdev_t *dev, UINT64 bytes);
int  ntfs_sync(ntfs_fs_t *fs);

/* Record-level helpers, used by the directory and data paths. */
int ntfs_record_read(ntfs_fs_t *fs, UINT32 rec, UINT8 *buf);
int ntfs_record_write(ntfs_fs_t *fs, UINT32 rec, UINT8 *buf);
int ntfs_record_alloc(ntfs_fs_t *fs, UINT32 *rec_out);
int ntfs_record_free(ntfs_fs_t *fs, UINT32 rec);
int ntfs_attr_load(ntfs_fs_t *fs, UINT32 rec, UINT32 type, ntfs_attr_t *out);
int ntfs_data_read(ntfs_fs_t *fs, UINT32 rec, UINT64 off, void *buf, UINT32 len);
int ntfs_data_write(ntfs_fs_t *fs, UINT32 rec, UINT64 off, const void *buf,
                    UINT32 len);
int ntfs_data_size(ntfs_fs_t *fs, UINT32 rec, UINT64 *size);
/* Empty the file's $DATA stream in place, freeing its clusters. The entry,
 * its name and its record number are left alone: this is what open(O_TRUNC)
 * needs, and what "unlink the entry, create a new file" cannot promise. */
int ntfs_data_truncate(ntfs_fs_t *fs, UINT32 rec);
int ntfs_record_type(ntfs_fs_t *fs, UINT32 rec, UINT16 *mode);

/* Space on the volume, for `df`, the file manager's status line and any
 * "is there room for this" question. NTFS keeps no free-cluster counter - the
 * only record of what is free is $Bitmap - so this counts it. Returns -1 when
 * the bitmap cannot be read: "unknown" must not be reported as "0 free". */
int ntfs_statfs(ntfs_fs_t *fs, UINT64 *total, UINT64 *free_bytes,
                const char **fstype);

/* Directory operations. */
UINT32 ntfs_lookup(ntfs_fs_t *fs, UINT32 dir, const char *name);
int    ntfs_readdir(ntfs_fs_t *fs, UINT32 dir,
                    void (*cb)(void *arg, UINT32 ino, const char *name),
                    void *arg);
UINT32 ntfs_creat(ntfs_fs_t *fs, UINT32 dir, const char *name);
UINT32 ntfs_mkdir(ntfs_fs_t *fs, UINT32 dir, const char *name);
UINT32 ntfs_create_with_data(ntfs_fs_t *fs, UINT32 dir, const char *name,
                             const UINT8 *data, UINT32 len);
int    ntfs_unlink(ntfs_fs_t *fs, UINT32 dir, const char *name);
int    ntfs_rename(ntfs_fs_t *fs, UINT32 olddir, const char *oldname,
                   UINT32 newdir, const char *newname);

/* The VFS adapter; declared as struct vfs_fs to avoid an include cycle. */
struct vfs_fs;
struct vfs_fs *ntfs_vfs(ntfs_fs_t *fs);
void ntfs_vfs_init(struct vfs_fs *view, ntfs_fs_t *fs);

/* Format a ramdisk, mount it and exercise the read/write paths. */
int ntfs_selftest(void);

#endif /* NOVUS_NTFS_H */
