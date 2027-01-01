#ifndef NOVUS_EXFAT_H
#define NOVUS_EXFAT_H

#include "novus/block.h"
#include "vfs.h"

/* The directory entries of the whole volume live in one table that grows by
 * doubling. It used to be a fixed array of 256 slots, and because the root
 * takes one of them a directory holding 255 files filled it: the 256th entry
 * made scan_dir() abandon the *whole* directory, so readdir failed and every
 * lookup inside it answered "no such file" - not "the first 255 are there".
 * The table is shared, entries are never released before unmount, and a
 * session that browsed a few medium directories therefore used it up for every
 * later directory as well.
 *
 * EXFAT_NODES_MAX is a memory bound, not a correctness one: a volume holding
 * more entries than this in one session is refused with an error instead of
 * being cut short. At 288 bytes a node it caps the table at 4.5 MiB. */
#define EXFAT_NODES_INIT 32u
#define EXFAT_NODES_MAX  (16u * 1024u)

/* Distinct units in the volume's up-case table. Windows writes ~1000 changed
 * mappings; the run-length encoding carries the identity runs cheaply, so the
 * pairs we keep are few. A table that needs more than this is not applied at
 * all (names then fold as ASCII only, the behaviour before this table existed)
 * rather than being applied halfway. */
#define EXFAT_UPCASE_MAX 2048u

typedef struct {
  UINT64 size;
  UINT64 valid;
  UINT64 entry_off; /* primary entry offset inside the parent directory */
  UINT32 first;
  UINT32 parent;
  UINT8 directory;
  UINT8 contiguous;
  UINT8 scanned;
  UINT8 used;
  UINT8 set_count;  /* primary + secondary entries; 0 for the root */
  UINT8 name_len;   /* UTF-16 units in the name */
  UINT16 pad;
  char name[VFS_NAME_MAX + 1u];
} exfat_node_t;

typedef struct {
  blkdev_t *dev;
  UINT64 start;
  UINT64 sectors;
  UINT32 fat;
  UINT32 fat_all;
  UINT32 fat_len;
  UINT32 fat_count;
  UINT32 heap;
  UINT32 clusters;
  UINT32 cluster_sectors;
  UINT32 sector_bytes;
  UINT32 spb;
  UINT32 used;
  UINT32 up_count; /* mapped units in the volume's up-case table */
  UINT8 up_ok;     /* the table loaded and its checksum matched */
  UINT16 up_from[EXFAT_UPCASE_MAX];
  UINT16 up_to[EXFAT_UPCASE_MAX];
  /* Allocation bitmap cached from root entry 0x81; required for writes. */
  UINT32 bitmap_cluster;
  UINT64 bitmap_len;
  UINT8 bitmap_ok;
  UINT8 writable;
  /* Node table: one heap block of node_cap entries, of which `used` are live.
   * Inode numbers are indices into it, so growth copies the live part to a
   * larger block and the numbers stay valid. */
  UINT32 node_cap;
  exfat_node_t *nodes;
} exfat_fs_t;

int exfat_probe(blkdev_t *dev);
int exfat_mount(vfs_fs_t *view, exfat_fs_t *fs, blkdev_t *dev);
/* Release the node table. A struct that is cleared without this leaks the
 * block; mountcfg calls it in place of its bare memset. */
void exfat_unmount(exfat_fs_t *fs);

#endif
