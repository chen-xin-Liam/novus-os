/**
 * Novus OS - read-only ISO 9660 / Joliet / Rock Ridge volume reader.
 *
 * Joliet is preferred when present: it carries the original file names
 * (spaces, dots, case) that the disc builder publishes. Without Joliet, a
 * disc built with Rock Ridge (`genisoimage -R`, `mkisofs -R`, xorriso's
 * default on Linux) carries the same names in SUSP "NM" entries; reading
 * only the ISO identifiers showed those names folded to 8.3 upper case.
 * Directory entries are materialised into a fixed node table on first lookup.
 */
#ifndef NOVUS_ISO9660_H
#define NOVUS_ISO9660_H

#include "kernel.h"
#include "novus/block.h"
#include "vfs.h"

#define ISO9660_SECTOR      2048u
#define ISO9660_MAX_NODES   128u
#define ISO9660_ROOT_INO    1u
/* A file larger than one extent (4 GiB minus one, the most a directory
 * record's 32-bit length field can hold) is stored as several records with
 * the same name, all but the last carrying the multi-extent flag 0x80. A
 * boot disc rarely needs this; a backup disc or a disc image built on a
 * filesystem without a 4 GiB limit does. Four extents cover 16 GiB. */
#define ISO9660_MAX_EXTENTS 4u

typedef struct {
  char   name[VFS_NAME_MAX + 1u];
  UINT32 parent;
  UINT32 ext_lba[ISO9660_MAX_EXTENTS];  /* 2048-byte logical sectors */
  UINT32 ext_size[ISO9660_MAX_EXTENTS]; /* bytes in each extent */
  UINT64 size;                          /* total over every extent */
  UINT8  is_dir;
  UINT8  used;
  UINT8  scanned;
  UINT8  nextents;
} iso9660_node_t;

typedef struct iso9660_fs {
  blkdev_t *dev;
  UINT8     bounce[BLKDEV_BLOCK_MAX];
  UINT32    spb;
  UINT32    root_lba;
  UINT32    root_size;
  /* Volume Space Size of the descriptor the mount actually used, in 2048-byte
   * logical blocks. It is the only size a pressed disc carries - there is no
   * allocation table to count - so it is what `df` has to answer with. 0 when
   * the descriptor never filled the field in; clamped to what the medium can
   * hold by iso9660_mount(). */
  UINT32    vol_blocks;
  UINT8     joliet;
  UINT8     rr;      /* SUSP/Rock Ridge "SP" seen: read names from "NM" */
  UINT8     mounted;
  UINT32    used_nodes;
  iso9660_node_t nodes[ISO9660_MAX_NODES];
} iso9660_fs_t;

int    iso9660_mount(iso9660_fs_t *fs, blkdev_t *dev);
void   iso9660_unmount(iso9660_fs_t *fs);
UINT32 iso9660_lookup(iso9660_fs_t *fs, UINT32 dir, const char *name);
int    iso9660_readdir(iso9660_fs_t *fs, UINT32 dir, vfs_readdir_cb cb,
                       void *arg);
INT64  iso9660_read(iso9660_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                    UINT32 len);
int    iso9660_stat(iso9660_fs_t *fs, UINT32 ino, UINT64 *size,
                    UINT16 *mode);

/* Volume size for SYS_STATFS / `df`. A disc is closed media: `free` is always
 * 0, not "unknown". -1 when the volume was never mounted or the descriptor
 * carried no Volume Space Size (0 blocks), because answering 0 total would
 * claim an empty disc. Any out pointer may be NULL. */
int    iso9660_statfs(iso9660_fs_t *fs, UINT64 *total, UINT64 *freeb,
                      const char **fstype);

/* Fill a caller-owned vfs_fs_t view (one per mounted volume). */
void   iso9660_vfs_init(vfs_fs_t *view, iso9660_fs_t *fs);

#endif /* NOVUS_ISO9660_H */
