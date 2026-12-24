/**
 * Novus OS - shared block bounds validation.
 */

#include "ref_blk.h"

ref_status_t ref_blk_check(const ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           const VOID *buf) {
  if (!dev || !buf || count == 0u || dev->sector_size == 0u) {
    return REF_ERR_INVAL;
  }
  if (lba > dev->sectors || count > dev->sectors - lba) {
    return REF_ERR_INVAL;
  }
  return REF_OK;
}
