/**
 * Novus OS - legacy ATA/IDE PIO reference driver (LBA28 and LBA48).
 */

#ifndef NOVUS_REF_IDE_PIO_H
#define NOVUS_REF_IDE_PIO_H

#include "ref_blk.h"

#define REF_IDE_PRIMARY_BASE 0x1F0u
#define REF_IDE_SECONDARY_BASE 0x170u
#define REF_IDE_PRIMARY_CTRL 0x3F6u
#define REF_IDE_SECONDARY_CTRL 0x376u

#define REF_IDE_SR_ERR 0x01u
#define REF_IDE_SR_DRQ 0x08u
#define REF_IDE_SR_DF 0x20u
#define REF_IDE_SR_BSY 0x80u

#define REF_IDE_CMD_READ28 0x20u
#define REF_IDE_CMD_WRITE28 0x30u
#define REF_IDE_CMD_READ48 0x24u
#define REF_IDE_CMD_WRITE48 0x34u
#define REF_IDE_CMD_IDENTIFY 0xECu
#define REF_IDE_CMD_FLUSH 0xE7u

typedef struct {
  ref_io_t     io;
  UINT16       base;
  UINT16       ctrl;
  UINT8        drive;
  UINT8        model[41];
  ref_blkdev_t blkdev;
  BOOLEAN      present;
  BOOLEAN      lba48;
} ref_ide_t;

ref_status_t ref_ide_probe(ref_ide_t *ide, const ref_io_t *io, UINT16 base,
                           UINT16 ctrl, UINT8 drive);
ref_status_t ref_ide_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                          UINT8 *buf);
ref_status_t ref_ide_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           const UINT8 *buf);
VOID         ref_ide_bind(ref_ide_t *ide, ref_blkdev_t *out);

#endif /* NOVUS_REF_IDE_PIO_H */
