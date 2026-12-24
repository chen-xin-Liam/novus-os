/**
 * Host unit tests for the Novus reference storage drivers.
 *
 * Each controller is simulated at its register/queue interface; the real
 * probe, command construction, completion and block read/write paths run
 * unchanged against a 16-sector virtual disk.
 */

#include <stdio.h>
#include <string.h>
#include "ide_pio.h"
#include "ahci.h"
#include "nvme.h"

#define DISK_SECTORS 16u
#define DISK_BYTES (DISK_SECTORS * REF_BLK_SECTOR_SIZE)

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

static UINT8 g_disk[DISK_BYTES];

/* ------------------------------------------------------------------ IDE */

typedef struct {
  UINT8  cmd;
  UINT8  count;
  UINT8  lba[3];
  UINT8  head;
  UINT8  status;
  UINT16 id[256];
  UINT16 data_word;
  UINT16 buf_words[256];
  UINT32 buf_len;
  UINT32 buf_pos;
  UINT32 sector;
  UINT32 remaining;
  UINT8  phase; /* 0 idle, 1 identify, 2 read, 3 write */
} fake_ide_t;

static UINT8 ide_in8(UINT16 port, VOID *ctx) {
  fake_ide_t *f = (fake_ide_t *)ctx;
  (VOID) port;
  return f->status;
}

static VOID ide_out8(UINT16 port, UINT8 value, VOID *ctx) {
  fake_ide_t *f = (fake_ide_t *)ctx;
  switch (port & 0x07u) {
  case 0u:
    f->data_word = (UINT16)value;
    break;
  case 1u:
    break; /* features */
  case 2u:
    f->count = value;
    break;
  case 3u:
    f->lba[0] = value;
    break;
  case 4u:
    f->lba[1] = value;
    break;
  case 5u:
    f->lba[2] = value;
    break;
  case 6u:
    f->head = value;
    break;
  case 7u:
    f->cmd = value;
    if (value == REF_IDE_CMD_IDENTIFY) {
      f->status  = REF_IDE_SR_DRQ;
      f->phase   = 1u;
      f->buf_pos = 0u;
      f->buf_len = 256u;
      memcpy(f->buf_words, f->id, sizeof(f->id));
    } else if (value == REF_IDE_CMD_READ28 || value == REF_IDE_CMD_READ48) {
      f->status = REF_IDE_SR_DRQ;
      f->phase  = 2u;
      f->sector = (UINT32)f->lba[0] | ((UINT32)f->lba[1] << 8) |
                  ((UINT32)f->lba[2] << 16) |
                  ((UINT32)(f->head & 0x0Fu) << 24);
      f->remaining = f->count ? f->count : 256u;
    } else if (value == REF_IDE_CMD_WRITE28 || value == REF_IDE_CMD_WRITE48) {
      f->status = REF_IDE_SR_DRQ;
      f->phase  = 3u;
      f->sector = (UINT32)f->lba[0] | ((UINT32)f->lba[1] << 8) |
                  ((UINT32)f->lba[2] << 16) |
                  ((UINT32)(f->head & 0x0Fu) << 24);
      f->remaining = f->count ? f->count : 256u;
      f->buf_pos   = 0u;
    } else {
      f->status = 0u;
      f->phase  = 0u;
    }
    break;
  default:
    break;
  }
}

static UINT16 ide_in16(UINT16 port, VOID *ctx) {
  fake_ide_t *f = (fake_ide_t *)ctx;
  (VOID) port;
  if (f->phase == 1u || f->phase == 2u) {
    UINT16 w;
    if (f->phase == 1u) {
      w = f->buf_words[f->buf_pos++];
      if (f->buf_pos >= 256u) {
        f->phase  = 0u;
        f->status = 0u;
      }
    } else {
      UINT32 byte = (f->sector * REF_BLK_SECTOR_SIZE) + f->buf_pos * 2u;
      w           = (UINT16)((UINT16)g_disk[byte] | ((UINT16)g_disk[byte + 1u] << 8));
      if (++f->buf_pos >= REF_BLK_SECTOR_SIZE / 2u) {
        f->buf_pos = 0u;
        if (--f->remaining == 0u) {
          f->phase  = 0u;
          f->status = 0u;
        }
        f->sector++;
      }
    }
    return w;
  }
  return 0xFFFFu;
}

static VOID ide_out16(UINT16 port, UINT16 value, VOID *ctx) {
  fake_ide_t *f = (fake_ide_t *)ctx;
  (VOID) port;
  if (f->phase == 3u) {
    UINT32 byte       = (f->sector * REF_BLK_SECTOR_SIZE) + f->buf_pos * 2u;
    g_disk[byte]      = (UINT8)(value & 0xFFu);
    g_disk[byte + 1u] = (UINT8)(value >> 8);
    if (++f->buf_pos >= REF_BLK_SECTOR_SIZE / 2u) {
      f->buf_pos = 0u;
      f->sector++;
      if (--f->remaining == 0u) {
        f->phase  = 0u;
        f->status = 0u;
      }
    }
  }
}

static VOID ide_no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

static int test_ide(void) {
  fake_ide_t f  = {0};
  ref_io_t   io = {0};
  ref_ide_t  ide;
  UINT8      buf[REF_BLK_SECTOR_SIZE * 2u];
  UINT32     i;

  f.id[60]    = DISK_SECTORS;
  f.id[83]    = 0x0400u; /* LBA48 supported */
  f.id[27]    = ('N' << 8) | 'o';
  io.in8      = ide_in8;
  io.out8     = ide_out8;
  io.in16     = ide_in16;
  io.out16    = ide_out16;
  io.delay_us = ide_no_delay;
  io.ctx      = &f;

  CHECK(ref_ide_probe(&ide, &io, REF_IDE_PRIMARY_BASE,
                      REF_IDE_PRIMARY_CTRL, 0u) == REF_OK);
  CHECK(ide.present && ide.lba48 && ide.blkdev.sectors == DISK_SECTORS);
  CHECK(ide.model[0] == 'N' && ide.model[1] == 'o');

  memset(buf, 0, sizeof(buf));
  buf[0]                        = 0xA5u;
  buf[REF_BLK_SECTOR_SIZE + 5u] = 0x5Au;
  CHECK(ref_ide_write(&ide.blkdev, 3u, 2u, buf) == REF_OK);
  CHECK(g_disk[3u * REF_BLK_SECTOR_SIZE] == 0xA5u);
  CHECK(g_disk[4u * REF_BLK_SECTOR_SIZE + 5u] == 0x5Au);

  memset(buf, 0, sizeof(buf));
  CHECK(ref_ide_read(&ide.blkdev, 3u, 2u, buf) == REF_OK);
  CHECK(buf[0] == 0xA5u && buf[REF_BLK_SECTOR_SIZE + 5u] == 0x5Au);
  CHECK(ref_ide_read(&ide.blkdev, DISK_SECTORS, 1u, buf) == REF_ERR_INVAL);
  for (i = 0; i < REF_BLK_SECTOR_SIZE; ++i)
    CHECK(buf[i] == g_disk[3u * REF_BLK_SECTOR_SIZE + i]);
  printf("block.ide-pio: PASS\n");
  return 0;
}

/* ----------------------------------------------------------------- AHCI */

typedef struct {
  UINT32 hba[0x100];
  UINT32 port[0x40];
} fake_ahci_mmio_t;

typedef struct {
  fake_ahci_mmio_t mmio;
  UINT64           hba_base;
} fake_ahci_t;

static UINT32 ahci_mmio_read32(UINT64 addr, VOID *ctx) {
  fake_ahci_t *f   = (fake_ahci_t *)ctx;
  UINT64       off = addr - f->hba_base;
  if (off >= 0x100u && off < 0x100u + 0x40u) {
    return f->mmio.port[(off - 0x100u) / 4u];
  }
  if (off < sizeof(f->mmio.hba))
    return f->mmio.hba[off / 4u];
  return 0xFFFFFFFFu;
}

static VOID ahci_mmio_write32(UINT64 addr, UINT32 value, VOID *ctx) {
  fake_ahci_t *f   = (fake_ahci_t *)ctx;
  UINT64       off = addr - f->hba_base;
  if (off >= 0x100u && off < 0x100u + 0x40u) {
    UINT32 idx        = (UINT32)((off - 0x100u) / 4u);
    f->mmio.port[idx] = value;
    if (idx == REF_AHCI_PORT_CI / 4u && (value & 1u) != 0u) {
      /* Execute slot 0 immediately and clear the issue bit. */
      UINT64 clb = (UINT64)f->mmio.port[REF_AHCI_PORT_CLB / 4u] |
                   ((UINT64)f->mmio.port[REF_AHCI_PORT_CLBU / 4u] << 32);
      UINT32 *hdr    = (UINT32 *)(UINTN)clb;
      UINT64  ctba   = (UINT64)hdr[2] | ((UINT64)hdr[3] << 32);
      UINT8  *table  = (UINT8 *)(UINTN)ctba;
      UINT8  *fis    = table;
      UINT32 *prd    = (UINT32 *)(table + 0x80u);
      UINT32  bytes  = (prd[2] & 0x003FFFFFu) + 1u;
      UINT8  *target = (UINT8 *)(UINTN)(((UINT64)prd[0]) |
                                       ((UINT64)prd[1] << 32));
      UINT64  lba    = (UINT64)fis[6] | ((UINT64)fis[7] << 8) |
                   ((UINT64)fis[8] << 16) | ((UINT64)fis[10] << 24) |
                   ((UINT64)fis[11] << 32) | ((UINT64)fis[12] << 40);
      if (fis[4] == REF_AHCI_CMD_IDENTIFY) {
        /* IDENTIFY always returns exactly 512 bytes of device data. */
        UINT16 identify_words[256] = {0};
        identify_words[60]         = DISK_SECTORS;
        identify_words[27]         = ('Q' << 8) | 'E';
        memcpy(target, identify_words, sizeof(identify_words));
      } else if (fis[4] == REF_AHCI_CMD_READ_DMA_EXT) {
        memcpy(target, g_disk + lba * REF_BLK_SECTOR_SIZE, bytes);
      } else if (fis[4] == REF_AHCI_CMD_WRITE_DMA_EXT) {
        memcpy(g_disk + lba * REF_BLK_SECTOR_SIZE, target, bytes);
      }
      hdr[1] = bytes; /* PRDBC */
      f->mmio.port[idx] &= ~1u;
    }
    return;
  }
  if (off < sizeof(f->mmio.hba)) {
    if (off == REF_AHCI_HBA_GHC)
      value &= (UINT32)~REF_AHCI_GHC_HR;
    f->mmio.hba[off / 4u] = value;
  }
}

static VOID ahci_no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

static int test_ahci(void) {
  fake_ahci_t    f  = {0};
  ref_io_t       io = {0};
  ref_ahci_t     ahci;
  ref_ahci_dma_t dma = {0};
  static UINT8   cmd_list[32u * 32u];
  static UINT8   cmd_table[256];
  static UINT8   identify[512];
  UINT8          buf[REF_BLK_SECTOR_SIZE];

  f.hba_base                           = 0x100000000ULL;
  f.mmio.hba[REF_AHCI_HBA_PI / 4u]     = 1u;
  f.mmio.port[REF_AHCI_PORT_SSTS / 4u] = REF_AHCI_SSTS_DET_PRESENT;
  f.mmio.port[REF_AHCI_PORT_SIG / 4u]  = REF_AHCI_SIG_SATA;
  dma.cmd_list                         = cmd_list;
  dma.cmd_table                        = cmd_table;
  dma.identify                         = identify;
  io.mmio_read32                       = ahci_mmio_read32;
  io.mmio_write32                      = ahci_mmio_write32;
  io.delay_us                          = ahci_no_delay;
  io.ctx                               = &f;

  CHECK(ref_ahci_probe_port(&ahci, &io, f.hba_base, 0u, &dma) == REF_OK);
  CHECK(ahci.present && ahci.blkdev.sectors == DISK_SECTORS);
  CHECK(ahci.model[0] == 'Q' && ahci.model[1] == 'E');

  memset(buf, 0x33u, sizeof(buf));
  CHECK(ref_ahci_write(&ahci.blkdev, 7u, 1u, buf) == REF_OK);
  memset(buf, 0, sizeof(buf));
  CHECK(ref_ahci_read(&ahci.blkdev, 7u, 1u, buf) == REF_OK);
  CHECK(buf[0] == 0x33u && buf[511] == 0x33u);
  printf("block.ahci: PASS\n");
  return 0;
}

/* ---------------------------------------------------------------- NVMe */

typedef struct {
  UINT32 regs[0x200];
  UINT64 hba_base;
  UINT64 admin_sq_addr;
  UINT64 admin_cq_addr;
  UINT64 io_sq_addr;
  UINT64 io_cq_addr;
  UINT16 cq_head[2];
  UINT16 cq_phase[2];
  UINT16 sq_tail[2];
} fake_nvme_t;

static UINT32 nvme_mmio_read32(UINT64 addr, VOID *ctx) {
  fake_nvme_t *f   = (fake_nvme_t *)ctx;
  UINT64       off = addr - f->hba_base;
  if (off < sizeof(f->regs))
    return f->regs[off / 4u];
  return 0xFFFFFFFFu;
}

static VOID nvme_mmio_write32(UINT64 addr, UINT32 value, VOID *ctx) {
  fake_nvme_t *f   = (fake_nvme_t *)ctx;
  UINT64       off = addr - f->hba_base;
  if (off < sizeof(f->regs)) {
    f->regs[off / 4u] = value;
    if (off == REF_NVME_REG_CC) {
      f->regs[REF_NVME_REG_CSTS / 4u] =
        (value & REF_NVME_CC_EN) ? REF_NVME_CSTS_RDY : 0u;
    }
    if (off == REF_NVME_REG_ASQ) {
      f->admin_sq_addr = (UINT64)value |
                         ((UINT64)f->regs[(REF_NVME_REG_ASQ + 4u) / 4u] << 32);
    }
    if (off == REF_NVME_REG_ASQ + 4u) {
      f->admin_sq_addr = ((UINT64)value << 32) |
                         (UINT64)f->regs[REF_NVME_REG_ASQ / 4u];
    }
    if (off == REF_NVME_REG_ACQ) {
      f->admin_cq_addr = (UINT64)value |
                         ((UINT64)f->regs[(REF_NVME_REG_ACQ + 4u) / 4u] << 32);
    }
    if (off == REF_NVME_REG_ACQ + 4u) {
      f->admin_cq_addr = ((UINT64)value << 32) |
                         (UINT64)f->regs[REF_NVME_REG_ACQ / 4u];
    }
    return;
  }
  if (off >= REF_NVME_DBELL_BASE && off < REF_NVME_DBELL_BASE + 0x40u) {
    UINT32  idx = (UINT32)((off - REF_NVME_DBELL_BASE) / 4u);
    UINT16  qid = (UINT16)(idx / 2u);
    BOOLEAN sq  = (idx % 2u) == 0u;
    if (sq && qid < 2u) {
      f->sq_tail[qid] = (UINT16)value;
      {
        UINT16          tail = (UINT16)((value - 1u) % REF_NVME_QUEUE_SIZE);
        UINT16          cqid = qid;
        ref_nvme_sqe_t *sqe;
        ref_nvme_cqe_t *cqe;
        UINT16          head = f->cq_head[cqid];
        if (qid == 0u) {
          sqe = (ref_nvme_sqe_t *)(UINTN)f->admin_sq_addr;
          cqe = (ref_nvme_cqe_t *)(UINTN)f->admin_cq_addr;
        } else {
          /* I/O SQ and CQ addresses were passed in CREATE_SQ / CREATE_CQ. */
          sqe = (ref_nvme_sqe_t *)(UINTN)f->io_sq_addr;
          cqe = (ref_nvme_cqe_t *)(UINTN)f->io_cq_addr;
        }
        sqe += tail;
        cqe += head;
        if (qid == 0u && sqe->opcode == REF_NVME_OP_CREATE_CQ) {
          f->io_cq_addr = sqe->prp1;
        } else if (qid == 0u && sqe->opcode == REF_NVME_OP_CREATE_SQ) {
          f->io_sq_addr = sqe->prp1;
        } else if (qid == 0u && sqe->opcode == REF_NVME_OP_IDENTIFY) {
          UINT8 *identify_buf = (UINT8 *)(UINTN)sqe->prp1;
          UINT32 b;
          memset(identify_buf, 0, REF_NVME_IDENTIFY_SIZE);
          for (b = 0; b < 8u; ++b) {
            identify_buf[b] = (UINT8)((DISK_SECTORS >> (8u * b)) & 0xFFu);
          }
          identify_buf[128u] = 9u; /* 512-byte logical blocks */
        } else if (sqe->opcode == REF_NVME_OP_READ ||
                   sqe->opcode == REF_NVME_OP_WRITE) {
          UINT64 lba   = (UINT64)sqe->cdw10 | ((UINT64)sqe->cdw11 << 32);
          UINT32 count = sqe->cdw12 + 1u;
          UINT32 bytes = count * REF_BLK_SECTOR_SIZE;
          UINT8 *buf   = (UINT8 *)(UINTN)sqe->prp1;
          if (sqe->opcode == REF_NVME_OP_READ) {
            memcpy(buf, g_disk + lba * REF_BLK_SECTOR_SIZE, bytes);
          } else {
            memcpy(g_disk + lba * REF_BLK_SECTOR_SIZE, buf, bytes);
          }
        }
        cqe->cid    = sqe->cid;
        cqe->status = (UINT16)(f->cq_phase[cqid] << 15);
        head        = (UINT16)((head + 1u) % REF_NVME_QUEUE_SIZE);
        if (head == 0u)
          f->cq_phase[cqid] ^= 1u;
        f->cq_head[cqid] = head;
      }
    }
  }
}

static VOID nvme_no_delay(UINT32 us, VOID *ctx) {
  (VOID) us;
  (VOID) ctx;
}

static int test_nvme(void) {
  fake_nvme_t              f  = {0};
  ref_io_t                 io = {0};
  ref_nvme_t               nvme;
  static ref_nvme_queues_t queues;
  UINT8                    buf[REF_BLK_SECTOR_SIZE * 2u];

  f.hba_base                    = 0x200000000ULL;
  f.regs[REF_NVME_REG_CAP / 4u] = 0x0Fu;
  io.mmio_read32                = nvme_mmio_read32;
  io.mmio_write32               = nvme_mmio_write32;
  io.delay_us                   = nvme_no_delay;
  io.ctx                        = &f;

  CHECK(ref_nvme_probe(&nvme, &io, f.hba_base, 1u, &queues) == REF_OK);
  CHECK(nvme.present && nvme.block_size == 512u &&
        nvme.blkdev.sectors == DISK_SECTORS);

  memset(buf, 0x77u, sizeof(buf));
  CHECK(ref_nvme_write(&nvme.blkdev, 9u, 2u, buf) == REF_OK);
  memset(buf, 0, sizeof(buf));
  CHECK(ref_nvme_read(&nvme.blkdev, 9u, 2u, buf) == REF_OK);
  CHECK(buf[0] == 0x77u && buf[REF_BLK_SECTOR_SIZE] == 0x77u);
  CHECK(ref_nvme_read(&nvme.blkdev, 0u, REF_NVME_MAX_XFER_BLOCKS + 1u, buf) ==
        REF_ERR_INVAL);
  printf("block.nvme: PASS\n");
  return 0;
}

int main(void) {
  if (test_ide() || test_ahci() || test_nvme())
    return 1;
  printf("block: all reference tests passed\n");
  return 0;
}
