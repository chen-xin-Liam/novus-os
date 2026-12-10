#ifndef NOVUS_EXFAT_H
#define NOVUS_EXFAT_H

#include "blkdev.h"
#include "vfs.h"

#define EXFAT_MAX_NODES 256u

/* Distinct units in the volume's up-case table. Windows writes ~1000 changed
 * mappings; the run-length encoding carries the identity runs cheaply, so the
 * pairs we keep are few. A table that needs more than this is not applied at
 * all (names then fold as ASCII only, the behaviour before this table existed)
 * rather than being applied halfway. */
#define EXFAT_UPCASE_MAX 2048u

typedef struct {
  UINT64 size;
  UINT64 valid;
  UINT32 first;
  UINT32 parent;
  UINT8 directory;
  UINT8 contiguous;
  UINT8 scanned;
  char name[VFS_NAME_MAX + 1u];
} exfat_node_t;

typedef struct {
  blkdev_t *dev;
  UINT64 start;
  UINT64 sectors;
  UINT32 fat;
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
  exfat_node_t nodes[EXFAT_MAX_NODES];
} exfat_fs_t;

int exfat_probe(blkdev_t *dev);
int exfat_mount(vfs_fs_t *view, exfat_fs_t *fs, blkdev_t *dev);

#endif
