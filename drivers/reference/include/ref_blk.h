/**
 * Novus OS - block device contract for the reference storage drivers.
 *
 * Mirrors the 512-byte-sector semantics of include/novus/block.h so the
 * storage reference drivers can be bound to the Novus VFS without changing
 * their command logic.
 */

#ifndef NOVUS_REF_BLK_H
#define NOVUS_REF_BLK_H

#include "ref_io.h"

#define REF_BLK_SECTOR_SIZE 512u

typedef struct ref_blkdev ref_blkdev_t;

struct ref_blkdev {
  char    name[32];
  UINT64  sectors;
  UINT32  sector_size;
  BOOLEAN read_only;
  ref_status_t (*read)(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                       UINT8 *buf);
  ref_status_t (*write)(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                        const UINT8 *buf);
  VOID *priv;
};

ref_status_t ref_blk_check(const ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           const VOID *buf);

#endif /* NOVUS_REF_BLK_H */
