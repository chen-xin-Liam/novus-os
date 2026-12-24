/**
 * Novus OS - read-only FAT12/16/32 volume reader.
 *
 * Used for ESP images and USB sticks. Directory entries are materialised
 * into a fixed node table on first lookup; inode numbers are indices into
 * that table. Writes are refused by the VFS adapter.
 */
#ifndef NOVUS_FAT_H
#define NOVUS_FAT_H

#include "kernel.h"
#include "novus/block.h"
#include "vfs.h"

#define FAT_MAX_NODES 128u
#define FAT_NAME_MAX  VFS_NAME_MAX
#define FAT_ROOT_INO  1u
#define FAT_LFN_CHARS 255u /* a VFAT long name is at most 255 UTF-16 units */
/* Storage for a fragment chain: 20 fragments of 13 units each. The last
 * fragment of a 255-unit name runs past the name itself, so the buffer is
 * the chain's size rather than the name's. */
#define FAT_LFN_UNITS (20u * 13u)

typedef struct {
  char   name[FAT_NAME_MAX + 1u];
  UINT32 parent;
  UINT32 first_cluster; /* 0 = fixed FAT12/16 root directory */
  UINT32 size;
  UINT8  is_dir;
  UINT8  used;
  UINT8  scanned;
  UINT8  pad;
} fat_node_t;

typedef struct fat_fs {
  blkdev_t *dev;
  UINT8     bounce[BLKDEV_BLOCK_MAX];
  UINT32    spb;             /* 512-byte sectors per hardware block */
  UINT32    bytes_per_sec;
  UINT32    sec_per_clus;
  UINT32    reserved;
  UINT32    fat_start;
  UINT32    fat_size;        /* sectors per FAT */
  UINT32    num_fats;
  UINT32    root_entries;
  UINT32    root_dir_start;
  UINT32    root_dir_sectors;
  UINT32    data_start;      /* 512-byte sector index */
  UINT32    root_cluster;
  UINT32    eoc;             /* first end-of-chain mark for this FAT width */
  UINT32    cluster_count;   /* data clusters on the volume */
  UINT32    max_cluster;     /* highest cluster number that exists (count+1) */
  UINT32    used_nodes;
  /* Sequential-read cursor. fat_read() walks a cluster chain from the file's
   * first cluster, so restarting that walk on every call made one 4 KiB chunk
   * of a 5 MiB file cost thousands of FAT sector reads (quadratic in the file
   * size - the viewer read such a photo for minutes). These three fields
   * remember the cluster the previous call stopped at, for that file only. */
  UINT32    cur_ino;        /* 0 = no cursor */
  UINT64    cur_off;        /* file offset where cur_clus starts */
  UINT32    cur_clus;
  UINT8     fat_type;        /* 12, 16 or 32 */
  UINT8     mounted;
  /* Long-name state for the directory walk in progress. The 0x0F fragments
   * that carry a VFAT long name sit immediately in front of the short entry
   * they belong to and run backwards, and a run may straddle a sector
   * boundary, so the fragments have to be accumulated across sectors. */
  UINT8     lfn_seq;         /* fragment count of the run, 0 = no run */
  UINT8     lfn_next;        /* fragment number expected next */
  UINT8     lfn_have;        /* fragments accepted so far */
  UINT8     lfn_sum;         /* checksum every fragment must carry */
  UINT16    lfn_chars[FAT_LFN_UNITS];
  fat_node_t nodes[FAT_MAX_NODES];
} fat_fs_t;

int    fat_mount(fat_fs_t *fs, blkdev_t *dev);
void   fat_unmount(fat_fs_t *fs);
UINT32 fat_lookup(fat_fs_t *fs, UINT32 dir, const char *name);
int    fat_readdir(fat_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg);
INT64  fat_read(fat_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len);
int    fat_stat(fat_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode);
/* Volume size and free space, counted from the allocation table (FAT keeps no
 * free-cluster counter). Returns -1 when the FAT cannot be read: "unknown" is
 * not "0 free". */
int    fat_statfs(fat_fs_t *fs, UINT64 *total, UINT64 *free_bytes,
                  const char **fstype);

/* Debug-only low-level helpers. They are deliberately not part of the VFS
 * adapter: the mounted volume stays read-only for ordinary file calls. */
int    fat_volume_label(fat_fs_t *fs, char out[12]);
int    fat_write_file(fat_fs_t *fs, const char *name, const void *data,
                      UINT32 len);

/* Fill a caller-owned vfs_fs_t view (one per mounted volume). */
void   fat_vfs_init(vfs_fs_t *view, fat_fs_t *fs);

#endif /* NOVUS_FAT_H */
