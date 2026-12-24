/**
 * Novus OS - AHCI SATA driver (clean-room implementation).
 *
 * Own register/command-table layout derived from the AHCI specification;
 * command submission uses one slot per port with a bounded completion poll
 * and PRDT validation. No third-party source code is used.
 */

#include "ahci.h"

#define REF_AHCI_WAIT_SPINS 200000u

typedef struct __attribute__((packed)) {
  UINT32 flags;
  UINT32 prdbc;
  UINT32 ctba;
  UINT32 ctbau;
  UINT32 reserved[4];
} ref_ahci_cmd_hdr_t;

typedef struct __attribute__((packed)) {
  UINT64 dba;
  UINT32 dbc; /* byte count - 1, bit31 = interrupt on completion */
  UINT32 reserved;
} ref_ahci_prd_t;

typedef struct __attribute__((packed)) {
  UINT8          cfis[16];
  UINT8          atapi[16];
  UINT8          reserved[0x60];
  ref_ahci_prd_t prd[REF_AHCI_PRDT_ENTRIES];
} ref_ahci_cmd_table_t;

static UINT32 rd(const ref_ahci_t *a, UINT32 off) {
  return ref_mmio_read32(&a->io, a->hba_base + off);
}

static VOID wr(const ref_ahci_t *a, UINT32 off, UINT32 val) {
  ref_mmio_write32(&a->io, a->hba_base + off, val);
}

static UINT32 prd(const ref_ahci_t *a, UINT32 off) {
  return ref_mmio_read32(&a->io, a->port_base + off);
}

static VOID pwr(const ref_ahci_t *a, UINT32 off, UINT32 val) {
  ref_mmio_write32(&a->io, a->port_base + off, val);
}

static BOOLEAN port_idle(ref_ahci_t *a) {
  UINT32 i;
  for (i = 0; i < REF_AHCI_WAIT_SPINS; ++i) {
    UINT32 cmd = prd(a, REF_AHCI_PORT_CMD);
    UINT32 tfd = prd(a, REF_AHCI_PORT_TFD);
    if ((cmd & (REF_AHCI_CMD_CR | REF_AHCI_CMD_FR)) == 0u &&
        (tfd & (REF_AHCI_TFD_BSY | REF_AHCI_TFD_DRQ)) == 0u) {
      return TRUE;
    }
    ref_delay_us(&a->io, 1u);
  }
  return FALSE;
}

static VOID build_h2d_fis(UINT8 *fis, UINT8 command, UINT64 lba,
                          UINT16 count) {
  fis[0]  = REF_AHCI_FIS_H2D;
  fis[1]  = 0x80u; /* command update */
  fis[2]  = 0;
  fis[3]  = 0;
  fis[4]  = command;
  fis[5]  = 0;
  fis[6]  = (UINT8)(lba & 0xFFu);
  fis[7]  = (UINT8)((lba >> 8) & 0xFFu);
  fis[8]  = (UINT8)((lba >> 16) & 0xFFu);
  fis[9]  = 0x40u; /* LBA mode */
  fis[10] = (UINT8)((lba >> 24) & 0xFFu);
  fis[11] = (UINT8)((lba >> 32) & 0xFFu);
  fis[12] = (UINT8)((lba >> 40) & 0xFFu);
  fis[13] = 0;
  fis[14] = (UINT8)(count & 0xFFu);
  fis[15] = (UINT8)((count >> 8) & 0xFFu);
}

static ref_status_t issue_command(ref_ahci_t *a, UINT8 command, UINT64 lba,
                                  UINT16 sectors, UINT8 *buf) {
  ref_ahci_cmd_hdr_t   *hdr;
  ref_ahci_cmd_table_t *tbl;
  UINT32                bytes = (UINT32)sectors * REF_BLK_SECTOR_SIZE;
  UINT32                nprd, i, spins;
  UINT32                ctba;

  if (!a->present || !port_idle(a))
    return REF_ERR_BUSY;
  hdr  = (ref_ahci_cmd_hdr_t *)a->dma.cmd_list;
  tbl  = (ref_ahci_cmd_table_t *)a->dma.cmd_table;
  *hdr = (ref_ahci_cmd_hdr_t){0};
  *tbl = (ref_ahci_cmd_table_t){0};

  hdr->flags = (UINT32)sizeof(tbl->cfis) | (bytes != 0u ? 0x00000100u : 0u);
  build_h2d_fis(tbl->cfis, command, lba, sectors);

  if (bytes != 0u) {
    if (!buf || bytes > REF_AHCI_PRDT_ENTRIES * 1048576u) {
      return REF_ERR_INVAL;
    }
    nprd = (bytes + 1048575u) / 1048576u;
    for (i = 0; i < nprd; ++i) {
      UINT32 chunk    = (bytes > 1048576u) ? 1048576u : bytes;
      UINT64 addr     = (UINT64)(UINTN)(buf + i * 1048576u);
      tbl->prd[i].dba = addr;
      tbl->prd[i].dbc = chunk - 1u;
      bytes -= chunk;
    }
  }

  ctba       = (UINT32)((UINTN)tbl & 0xFFFFFFFFu);
  hdr->ctba  = ctba;
  hdr->ctbau = (UINT32)((UINTN)tbl >> 32);
  pwr(a, REF_AHCI_PORT_IS, 0xFFFFFFFFu);
  pwr(a, REF_AHCI_PORT_CI, 1u); /* slot 0 */

  for (spins = 0; spins < REF_AHCI_WAIT_SPINS; ++spins) {
    UINT32 tfd = prd(a, REF_AHCI_PORT_TFD);
    UINT32 ci  = prd(a, REF_AHCI_PORT_CI);
    if (tfd & (REF_AHCI_TFD_ERR | REF_AHCI_TFD_DRQ))
      return REF_ERR_IO;
    if ((ci & 1u) == 0u) {
      UINT32 expected = (UINT32)sectors * REF_BLK_SECTOR_SIZE;
      return (hdr->prdbc == expected) ? REF_OK : REF_ERR_IO;
    }
    ref_delay_us(&a->io, 1u);
  }
  return REF_ERR_TIMEOUT;
}

ref_status_t ref_ahci_probe_port(ref_ahci_t *ahci, const ref_io_t *io,
                                 UINT64 hba_base, UINT8 port,
                                 const ref_ahci_dma_t *dma) {
  UINT32       pi, ssts, sig, i;
  ref_status_t rc;
  UINT16      *id;

  if (!ahci || !io || !dma || !dma->cmd_list || !dma->cmd_table ||
      !dma->identify || port >= 32u) {
    return REF_ERR_INVAL;
  }
  *ahci           = (ref_ahci_t){0};
  ahci->io        = *io;
  ahci->hba_base  = hba_base;
  ahci->port      = port;
  ahci->port_base = hba_base + REF_AHCI_PORT_BASE +
                    (UINT64)port * REF_AHCI_PORT_STRIDE;
  ahci->dma     = *dma;
  ahci->present = FALSE;

  wr(ahci, REF_AHCI_HBA_GHC, REF_AHCI_GHC_AE | REF_AHCI_GHC_HR);
  for (i = 0; i < REF_AHCI_WAIT_SPINS && (rd(ahci, REF_AHCI_HBA_GHC) &
                                          REF_AHCI_GHC_HR) != 0u;
       ++i) {
    ref_delay_us(&ahci->io, 1u);
  }
  wr(ahci, REF_AHCI_HBA_GHC, REF_AHCI_GHC_AE);
  pi = rd(ahci, REF_AHCI_HBA_PI);
  if ((pi & (1u << port)) == 0u)
    return REF_ERR_NODEV;

  ssts = prd(ahci, REF_AHCI_PORT_SSTS) & 0x0Fu;
  sig  = prd(ahci, REF_AHCI_PORT_SIG);
  if (ssts != REF_AHCI_SSTS_DET_PRESENT || sig != REF_AHCI_SIG_SATA) {
    return REF_ERR_NODEV;
  }
  if (!port_idle(ahci))
    return REF_ERR_BUSY;

  pwr(ahci, REF_AHCI_PORT_CLB, (UINT32)((UINTN)dma->cmd_list & 0xFFFFFFFFu));
  pwr(ahci, REF_AHCI_PORT_CLBU,
      (UINT32)((UINTN)dma->cmd_list >> 32));
  pwr(ahci, REF_AHCI_PORT_CMD, prd(ahci, REF_AHCI_PORT_CMD) | REF_AHCI_CMD_FER);
  if (!port_idle(ahci))
    return REF_ERR_BUSY;

  ahci->present = TRUE;
  rc            = issue_command(ahci, REF_AHCI_CMD_IDENTIFY, 0, 1u, dma->identify);
  if (rc != REF_OK) {
    ahci->present = FALSE;
    return rc;
  }

  id                       = (UINT16 *)dma->identify;
  ahci->blkdev.name[0]     = 'a';
  ahci->blkdev.name[1]     = 'h';
  ahci->blkdev.name[2]     = 'c';
  ahci->blkdev.name[3]     = 'i';
  ahci->blkdev.name[4]     = (char)('0' + port);
  ahci->blkdev.sector_size = REF_BLK_SECTOR_SIZE;
  ahci->blkdev.sectors     = (UINT64)id[60] | ((UINT64)id[61] << 16);
  ahci->blkdev.read        = ref_ahci_read;
  ahci->blkdev.write       = ref_ahci_write;
  ahci->blkdev.priv        = ahci;
  for (i = 0; i < 20u; ++i) {
    UINT16 w                 = id[27u + i];
    ahci->model[i * 2u]      = (UINT8)(w >> 8);
    ahci->model[i * 2u + 1u] = (UINT8)(w & 0xFFu);
  }
  ahci->model[40] = 0;
  ahci->present   = TRUE;
  return REF_OK;
}

ref_status_t ref_ahci_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           UINT8 *buf) {
  ref_ahci_t  *a;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  a = (ref_ahci_t *)dev->priv;
  if (!a || !a->present)
    return REF_ERR_NODEV;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return issue_command(a, REF_AHCI_CMD_READ_DMA_EXT, lba, (UINT16)count, buf);
}

ref_status_t ref_ahci_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                            const UINT8 *buf) {
  ref_ahci_t  *a;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  a = (ref_ahci_t *)dev->priv;
  if (!a || !a->present || dev->read_only)
    return REF_ERR_NODEV;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return issue_command(a, REF_AHCI_CMD_WRITE_DMA_EXT, lba, (UINT16)count,
                       (UINT8 *)buf);
}
