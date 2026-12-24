/**
 * Novus OS - ATA/IDE PIO driver (clean-room implementation).
 *
 * Taskfile register sequencing is written directly against the ATA/ATAPI
 * command-set register model; device discovery uses IDENTIFY DEVICE and
 * bounds every poll and data transfer.
 */

#include "ide_pio.h"

#define REF_IDE_POLL_LIMIT 200000u

static BOOLEAN wait_status(const ref_ide_t *ide, UINT8 mask, UINT8 value) {
  UINT32 i;
  for (i = 0; i < REF_IDE_POLL_LIMIT; ++i) {
    UINT8 st = ref_in8(&ide->io, (UINT16)(ide->base + 7u));
    if ((st & mask) == value)
      return TRUE;
    if (st & (REF_IDE_SR_ERR | REF_IDE_SR_DF))
      return FALSE;
    ref_delay_us(&ide->io, 1u);
  }
  return FALSE;
}

static ref_status_t select_drive(ref_ide_t *ide, UINT64 lba, BOOLEAN lba48) {
  UINT8 head = lba48 ? 0x40u : 0x40u;
  if (!wait_status(ide, REF_IDE_SR_BSY, 0u))
    return REF_ERR_TIMEOUT;
  head |= (UINT8)((ide->drive & 0x01u) << 4);
  if (!lba48)
    head |= (UINT8)((lba >> 24) & 0x0Fu);
  ref_out8(&ide->io, (UINT16)(ide->base + 6u), head);
  ref_delay_us(&ide->io, 1u);
  return REF_OK;
}

static VOID read_words(ref_ide_t *ide, UINT16 *buf, UINT32 words) {
  UINT32 i;
  for (i = 0; i < words; ++i) {
    buf[i] = ref_in16(&ide->io, ide->base);
  }
}

static VOID write_words(ref_ide_t *ide, const UINT16 *buf, UINT32 words) {
  UINT32 i;
  for (i = 0; i < words; ++i) {
    ref_out16(&ide->io, ide->base, buf[i]);
  }
}

ref_status_t ref_ide_probe(ref_ide_t *ide, const ref_io_t *io, UINT16 base,
                           UINT16 ctrl, UINT8 drive) {
  UINT16       id[256];
  UINT32       i;
  ref_status_t rc;
  UINT64       sectors;

  if (!ide || !io)
    return REF_ERR_INVAL;
  *ide         = (ref_ide_t){0};
  ide->io      = *io;
  ide->base    = base;
  ide->ctrl    = ctrl;
  ide->drive   = drive;
  ide->present = FALSE;

  rc = select_drive(ide, 0, TRUE);
  if (rc != REF_OK)
    return rc;
  ref_out8(&ide->io, (UINT16)(ide->base + 2u), 0u);
  ref_out8(&ide->io, (UINT16)(ide->base + 3u), 0u);
  ref_out8(&ide->io, (UINT16)(ide->base + 4u), 0u);
  ref_out8(&ide->io, (UINT16)(ide->base + 5u), 0u);
  ref_out8(&ide->io, (UINT16)(ide->base + 7u), REF_IDE_CMD_IDENTIFY);
  if (!wait_status(ide, REF_IDE_SR_BSY, 0u) ||
      (ref_in8(&ide->io, (UINT16)(ide->base + 7u)) & REF_IDE_SR_DRQ) == 0u) {
    return REF_ERR_NODEV;
  }
  read_words(ide, id, 256u);
  if ((id[0] & 0x8000u) != 0u)
    return REF_ERR_NODEV; /* ATAPI signature */

  sectors    = (UINT64)id[60] | ((UINT64)id[61] << 16);
  ide->lba48 = (id[83] & 0x0400u) != 0u;
  for (i = 0; i < 20u; ++i) {
    UINT16 w                = id[27u + i];
    ide->model[i * 2u]      = (UINT8)(w >> 8);
    ide->model[i * 2u + 1u] = (UINT8)(w & 0xFFu);
  }
  ide->model[40] = 0;
  ide->present   = TRUE;
  ref_ide_bind(ide, &ide->blkdev);
  ide->blkdev.sectors = sectors;
  return REF_OK;
}

static ref_status_t ide_transfer(ref_ide_t *ide, UINT64 lba, UINT32 count,
                                 UINT8 *buf, BOOLEAN write) {
  BOOLEAN      lba48 = ide->lba48 && (lba >= 0x10000000ULL || count > 255u);
  UINT8        cmd   = write ? (lba48 ? REF_IDE_CMD_WRITE48 : REF_IDE_CMD_WRITE28)
                             : (lba48 ? REF_IDE_CMD_READ48 : REF_IDE_CMD_READ28);
  UINT32       i;
  ref_status_t rc;

  if (count == 0u || count > 65536u)
    return REF_ERR_INVAL;
  rc = select_drive(ide, lba, lba48);
  if (rc != REF_OK)
    return rc;

  ref_out8(&ide->io, (UINT16)(ide->base + 2u),
           lba48 ? (UINT8)((count >> 8) & 0xFFu) : (UINT8)count);
  ref_out8(&ide->io, (UINT16)(ide->base + 3u), (UINT8)(lba & 0xFFu));
  ref_out8(&ide->io, (UINT16)(ide->base + 4u), (UINT8)((lba >> 8) & 0xFFu));
  ref_out8(&ide->io, (UINT16)(ide->base + 5u), (UINT8)((lba >> 16) & 0xFFu));
  if (lba48) {
    ref_out8(&ide->io, (UINT16)(ide->base + 2u), (UINT8)(count & 0xFFu));
    ref_out8(&ide->io, (UINT16)(ide->base + 3u),
             (UINT8)((lba >> 24) & 0xFFu));
    ref_out8(&ide->io, (UINT16)(ide->base + 4u),
             (UINT8)((lba >> 32) & 0xFFu));
    ref_out8(&ide->io, (UINT16)(ide->base + 5u),
             (UINT8)((lba >> 40) & 0xFFu));
  }
  ref_out8(&ide->io, (UINT16)(ide->base + 7u), cmd);

  for (i = 0; i < count; ++i) {
    UINT16 words[REF_BLK_SECTOR_SIZE / 2u];
    if (!wait_status(ide, REF_IDE_SR_BSY | REF_IDE_SR_DRQ, REF_IDE_SR_DRQ)) {
      return REF_ERR_TIMEOUT;
    }
    if (write) {
      UINT32 w;
      for (w = 0; w < REF_BLK_SECTOR_SIZE / 2u; ++w) {
        words[w] = (UINT16)((UINT16)buf[w * 2u] |
                            ((UINT16)buf[w * 2u + 1u] << 8));
      }
      write_words(ide, words, REF_BLK_SECTOR_SIZE / 2u);
    } else {
      UINT32 w;
      read_words(ide, words, REF_BLK_SECTOR_SIZE / 2u);
      for (w = 0; w < REF_BLK_SECTOR_SIZE / 2u; ++w) {
        buf[w * 2u]      = (UINT8)(words[w] & 0xFFu);
        buf[w * 2u + 1u] = (UINT8)(words[w] >> 8);
      }
    }
    buf += REF_BLK_SECTOR_SIZE;
    if (!wait_status(ide, REF_IDE_SR_BSY, 0u))
      return REF_ERR_TIMEOUT;
  }
  if (write) {
    ref_out8(&ide->io, (UINT16)(ide->base + 7u), REF_IDE_CMD_FLUSH);
    if (!wait_status(ide, REF_IDE_SR_BSY, 0u))
      return REF_ERR_TIMEOUT;
  }
  return REF_OK;
}

ref_status_t ref_ide_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                          UINT8 *buf) {
  ref_ide_t   *ide;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  ide = (ref_ide_t *)dev->priv;
  if (!ide || !ide->present)
    return REF_ERR_NODEV;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return ide_transfer(ide, lba, count, buf, FALSE);
}

ref_status_t ref_ide_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           const UINT8 *buf) {
  ref_ide_t   *ide;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  ide = (ref_ide_t *)dev->priv;
  if (!ide || !ide->present || dev->read_only)
    return REF_ERR_NODEV;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return ide_transfer(ide, lba, count, (UINT8 *)buf, TRUE);
}

VOID ref_ide_bind(ref_ide_t *ide, ref_blkdev_t *out) {
  if (!ide || !out)
    return;
  *out             = (ref_blkdev_t){0};
  out->name[0]     = 'i';
  out->name[1]     = 'd';
  out->name[2]     = 'e';
  out->name[3]     = (char)('0' + ide->drive);
  out->sector_size = REF_BLK_SECTOR_SIZE;
  out->read        = ref_ide_read;
  out->write       = ref_ide_write;
  out->priv        = ide;
}
