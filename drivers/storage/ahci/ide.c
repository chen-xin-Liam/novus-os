/**
 * Novus OS - native IDE/ATA (PIIX3/ICH9) PIO driver (storage milestone).
 *
 * Kernel stage only. Detects the PCI IDE controller, then drives the classic
 * compatibility-mode I/O ports (0x1F0/0x3F6 primary, 0x170/0x376 secondary)
 * with PIO28/PIO48. This covers the disks AHCI/NVMe/USB do not - chiefly the
 * QEMU default "pc" machine's onboard IDE, which is detached from the boot
 * stage's firmware block-device list at ExitBootServices and would otherwise
 * be invisible to the kernel.
 */

#include "kernel.h"
#include "../smart.h"
#include "novus/block.h"
#include "pci.h"

/* Polling bound for a single command. Spinning here is fine: PIO is slow by
 * design and the kernel has no better use while a sector transfers. */
#define IDE_TIMEOUT 1000000

typedef struct {
  UINT16 cmd; /* command block base (data/err/.../status) */
  UINT16 ctl; /* control block base (alt status / device control) */
} ide_ch_t;

typedef struct {
  UINT16  cmd;
  UINT16  ctl;
  UINT8   drv;       /* 0 = master, 1 = slave */
  int     lba48;
  UINT64  sectors;
  int     smart_capable;
  char    model[24];
  char    serial[16];
  char    name[8];
  /* One drive at a time on a channel's command block. Reads and writes are
   * driven from whatever task issued them, and the idle sweep spins disks
   * down from the scheduler's context, so the command block needs to be
   * serialised just like the AHCI port's slot is. */
  volatile int locked;
  blkdev_t dev;
} ide_drive_t;

static ide_ch_t    g_ch[2];
static ide_drive_t g_drives[4];
static int         g_ndrives = 0;
static int         g_inited  = 0;

/* ---- port I/O (ring 0 only) ------------------------------------------- */

static inline UINT8 ide_inb(UINT16 p) {
  UINT8 v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "d"(p));
  return v;
}
static inline void ide_outb(UINT16 p, UINT8 v) {
  __asm__ volatile("outb %0, %1" :: "a"(v), "d"(p));
}
static inline UINT16 ide_inw(UINT16 p) {
  UINT16 v;
  __asm__ volatile("inw %1, %0" : "=a"(v) : "d"(p));
  return v;
}
static inline void ide_outw(UINT16 p, UINT16 v) {
  __asm__ volatile("outw %0, %1" :: "a"(v), "d"(p));
}

/* ---- low-level command flow ------------------------------------------- */

/* Serialise the command block of one drive. Bounded, like the AHCI port
 * lock: a caller that cannot take it reports -1 rather than waiting behind
 * a transfer it has no business joining. */
static int ide_lock(ide_drive_t *d) {
  int t;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    if (__sync_lock_test_and_set(&d->locked, 1) == 0) {
      return 0;
    }
  }
  return -1;
}

static void ide_unlock(ide_drive_t *d) { __sync_lock_release(&d->locked); }

static int ide_identify(ide_ch_t *c, UINT8 drv, UINT16 *id) {
  int    t;
  UINT16 i;

  ide_outb(c->ctl, 0x02);                          /* nIEN: no interrupts */
  ide_outb(c->cmd + 6, (UINT8)(0xE0u | (drv << 4)));
  ide_outb(c->cmd + 2, 0);
  ide_outb(c->cmd + 3, 0);
  ide_outb(c->cmd + 4, 0);
  ide_outb(c->cmd + 5, 0);
  ide_outb(c->cmd + 7, 0xEC);                      /* IDENTIFY DEVICE */
  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(c->cmd + 7) & 0x80u) == 0u) {
      break;                                       /* BSY cleared */
    }
  }
  {
    UINT8 s = ide_inb(c->cmd + 7);
    if ((s & 0x80u) != 0u) {
      return -1;                                   /* still busy: no device */
    }
    if ((s & 0x08u) == 0u) {
      return -1;                                   /* no DRQ: no device */
    }
  }
  for (i = 0; i < 256; i++) {
    id[i] = ide_inw(c->cmd + 0);
  }
  return 0;
}

static int ide_transfer(ide_drive_t *d, UINT64 sector, UINTN count,
                        UINT8 *buf, int write) {
  int    t;
  UINT16 i;
  UINTN  j;
  UINT16 cmd = (UINT16)(write ? (d->lba48 ? 0x34u : 0x30u)
                              : (d->lba48 ? 0x24u : 0x20u));
  UINT32 lo, hi;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & 0x80u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);
  if (d->lba48) {
    lo = (UINT32)(sector & 0x00FFFFFFu);
    hi = (UINT32)((sector >> 24) & 0x00FFFFFFu);
    ide_outb(d->cmd + 6, (UINT8)(0x40u | (d->drv << 4)));
    ide_outb(d->cmd + 2, (UINT8)((count >> 8) & 0xFFu));
    ide_outb(d->cmd + 2, (UINT8)(count & 0xFFu));
    ide_outb(d->cmd + 3, (UINT8)(lo & 0xFFu));
    ide_outb(d->cmd + 4, (UINT8)((lo >> 8) & 0xFFu));
    ide_outb(d->cmd + 5, (UINT8)((lo >> 16) & 0xFFu));
    ide_outb(d->cmd + 3, (UINT8)(hi & 0xFFu));
    ide_outb(d->cmd + 4, (UINT8)((hi >> 8) & 0xFFu));
    ide_outb(d->cmd + 5, (UINT8)((hi >> 16) & 0xFFu));
  } else {
    ide_outb(d->cmd + 6, (UINT8)(0xE0u | (d->drv << 4) |
                                 ((sector >> 24) & 0x0Fu)));
    ide_outb(d->cmd + 2, (UINT8)(count & 0xFFu));
    ide_outb(d->cmd + 3, (UINT8)(sector & 0xFFu));
    ide_outb(d->cmd + 4, (UINT8)((sector >> 8) & 0xFFu));
    ide_outb(d->cmd + 5, (UINT8)((sector >> 16) & 0xFFu));
  }
  ide_outb(d->cmd + 7, (UINT8)cmd);

  for (j = 0; j < count; j++) {
    for (t = 0; t < IDE_TIMEOUT; t++) {
      if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
        break;
      }
    }
    if (ide_inb(d->cmd + 7) & 0x80u) {
      return -1;
    }
    if (write) {
      for (i = 0; i < 256; i++) {
        ide_outw(d->cmd + 0, *(const UINT16 *)buf);
        buf += 2;
      }
    } else {
      for (i = 0; i < 256; i++) {
        *(UINT16 *)buf = ide_inw(d->cmd + 0);
        buf += 2;
      }
    }
  }
  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & 0x01u) {
    return -1;                                     /* ERR */
  }
  return 0;
}

/* ---- block device hooks ----------------------------------------------- */

static int ide_blk_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  UINT8       *u = (UINT8 *)buf;
  int          rc = 0;

  if (ide_lock(d) != 0) {
    return -1;
  }
  while (count != 0) {
    UINTN c = (count > 256) ? 256 : count;
    if (ide_transfer(d, sector, c, u, 0) != 0) {
      rc = -1;
      break;
    }
    sector += c;
    count  -= c;
    u      += c * BLKDEV_SECTOR_SIZE;
  }
  ide_unlock(d);
  return rc;
}

static int ide_blk_write(void *ctx, UINT64 sector, UINTN count,
                         const void *buf) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  UINT8       *u = (UINT8 *)(UINTN)buf;
  int          rc = 0;

  if (ide_lock(d) != 0) {
    return -1;
  }
  while (count != 0) {
    UINTN c = (count > 256) ? 256 : count;
    if (ide_transfer(d, sector, c, u, 1) != 0) {
      rc = -1;
      break;
    }
    sector += c;
    count  -= c;
    u      += c * BLKDEV_SECTOR_SIZE;
  }
  ide_unlock(d);
  return rc;
}

/* FLUSH CACHE / FLUSH CACHE EXT waits until the drive has copied its internal
 * write cache to the medium. Neither form carries a sector range or a data
 * phase, so only the device/head selection and the command byte are written;
 * LBA48-capable drives take the extended form so the flush stays valid above
 * the 28-bit limit. */
static int ide_flush(ide_drive_t *d) {
  int t;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & 0x80u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);
  ide_outb(d->cmd + 6, (UINT8)((d->lba48 ? 0x40u : 0xE0u) | (d->drv << 4)));
  ide_outb(d->cmd + 7, (UINT8)(d->lba48 ? 0xEAu : 0xE7u));
  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & (0x01u | 0x80u)) {
    return -1;
  }
  return 0;
}

static int ide_blk_flush(void *ctx) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  int          rc;

  if (ide_lock(d) != 0) {
    return -1;
  }
  rc = ide_flush(d);
  ide_unlock(d);
  return rc;
}

/* STANDBY IMMEDIATE (0xE0) parks the heads and stops the spindle. Like
 * FLUSH it has neither an LBA nor a data phase, so the device/head
 * register only carries the drive select - the LBA48 bit is deliberately
 * not set, because the command ignores it and a 28-bit drive may refuse a
 * selection it never advertised. A drive already at rest completes it
 * anyway, so repeating the command is harmless. */
static int ide_powerdown(ide_drive_t *d) {
  int t;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & 0x80u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);
  ide_outb(d->cmd + 6, (UINT8)(0xE0u | (d->drv << 4)));
  ide_outb(d->cmd + 7, 0xE0u);
  for (t = 0; t < IDE_TIMEOUT; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & (0x01u | 0x80u)) {
    return -1;
  }
  return 0;
}

/* CHECK POWER MODE (0xE5) answers with one 512-byte sector over PIO; the
 * first byte is 0xFF (active), 0x80 (idle) or 0x00 (standby). It is
 * polled with a much shorter bound than a transfer: several controllers
 * (QEMU's IDE among them) complete the command without ever raising DRQ,
 * and a query has no business holding the machine for a full timeout
 * when the honest answer is "unknown". */
#define IDE_POWER_POLL 20000

static int ide_power_state(ide_drive_t *d, UINT32 *state) {
  UINT16 buf[256];
  UINT8  byte;
  int    t;
  int    i;

  for (t = 0; t < IDE_POWER_POLL; t++) {
    if ((ide_inb(d->cmd + 7) & 0x80u) == 0u) {
      break;
    }
  }
  if (ide_inb(d->cmd + 7) & 0x80u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);
  ide_outb(d->cmd + 6, (UINT8)(0xE0u | (d->drv << 4)));
  ide_outb(d->cmd + 7, 0xE5u);
  for (t = 0; t < IDE_POWER_POLL; t++) {
    UINT8 st = ide_inb(d->cmd + 7);
    if ((st & 0x01u) != 0u) {
      return -1;                                   /* ERR */
    }
    if ((st & 0x80u) == 0u && (st & 0x08u) != 0u) {
      break;                                       /* BSY clear, DRQ set */
    }
  }
  if (t == IDE_POWER_POLL) {
    return -1;
  }
  for (i = 0; i < 256; i++) {
    buf[i] = ide_inw(d->cmd + 0);
  }
  byte = (UINT8)(buf[0] & 0xFFu);
  if (byte == 0xFFu) {
    *state = BLKDEV_POWER_ACTIVE;
  } else if (byte == 0x80u) {
    *state = BLKDEV_POWER_IDLE;
  } else if (byte == 0x00u) {
    *state = BLKDEV_POWER_STANDBY;
  } else if (byte == 0x40u) {
    *state = BLKDEV_POWER_SLEEP;
  } else {
    *state = BLKDEV_POWER_UNKNOWN;
  }
  return 0;
}

static int ide_blk_powerdown(void *ctx) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  int          rc;

  if (ide_lock(d) != 0) {
    return -1;
  }
  rc = ide_powerdown(d);
  ide_unlock(d);
  return rc;
}

static int ide_blk_power_state(void *ctx, UINT32 *state) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  int          rc;

  if (ide_lock(d) != 0) {
    return -1;
  }
  rc = ide_power_state(d, state);
  ide_unlock(d);
  return rc;
}

/* ATA SMART READ DATA / READ THRESHOLDS: command 0xB0 with the subcommand
 * in Features, one 512-byte sector requested, Sector Number=1 and the
 * cylinder pair 0x4F/0xC2 in LBA Mid/High. Device/Head is 0xA0 plus the
 * drive select bit. Returns 0 with 256 little-endian words in `buf`. */
static int ide_smart_read_data(ide_drive_t *d, UINT8 feature, UINT16 *buf) {
  int    t;
  UINT16 i;
  UINT8  st = 0;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    st = ide_inb(d->cmd + 7);
    if ((st & 0x80u) == 0u) {
      break;
    }
  }
  if ((st & 0x80u) != 0u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);                          /* nIEN */
  ide_outb(d->cmd + 6, (UINT8)(0xA0u | (d->drv << 4)));
  ide_outb(d->cmd + 1, feature);
  ide_outb(d->cmd + 2, 1u);                        /* one sector */
  ide_outb(d->cmd + 3, 1u);
  ide_outb(d->cmd + 4, 0x4Fu);
  ide_outb(d->cmd + 5, 0xC2u);
  ide_outb(d->cmd + 7, 0xB0u);                     /* SMART */
  for (t = 0; t < IDE_TIMEOUT; t++) {
    st = ide_inb(d->cmd + 7);
    if ((st & 0x01u) != 0u) {
      return -1;
    }
    if ((st & 0x80u) == 0u && (st & 0x08u) != 0u) {
      break;                                       /* BSY clear, DRQ set */
    }
  }
  if (t == IDE_TIMEOUT) {
    return -1;
  }
  for (i = 0; i < 256u; i++) {
    buf[i] = ide_inw(d->cmd + 0);
  }
  for (t = 0; t < IDE_TIMEOUT; t++) {
    st = ide_inb(d->cmd + 7);
    if ((st & 0x80u) == 0u) {
      break;
    }
  }
  if ((st & 0x80u) != 0u || (st & 0x01u) != 0u) {
    return -1;
  }
  return 0;
}

/* ATA SMART RETURN STATUS (Features=0xDA): after completion, Cylinder
 * Low/High (LBA Mid/High registers) hold 0x4F/0xC2 when no threshold was
 * exceeded, or 0xF4/0x2C when the drive predicts imminent failure. The
 * verdict is accepted even when the drive also sets ERR, since some
 * firmware reports the threshold this way. */
static int ide_smart_return_status(ide_drive_t *d, int *failing) {
  int   t;
  UINT8 st = 0;
  UINT8 cl;
  UINT8 ch;

  for (t = 0; t < IDE_TIMEOUT; t++) {
    st = ide_inb(d->cmd + 7);
    if ((st & 0x80u) == 0u) {
      break;
    }
  }
  if ((st & 0x80u) != 0u) {
    return -1;
  }
  ide_outb(d->ctl, 0x02);
  ide_outb(d->cmd + 6, (UINT8)(0xA0u | (d->drv << 4)));
  ide_outb(d->cmd + 1, 0xDAu);
  ide_outb(d->cmd + 2, 0u);
  ide_outb(d->cmd + 3, 0u);
  ide_outb(d->cmd + 4, 0x4Fu);
  ide_outb(d->cmd + 5, 0xC2u);
  ide_outb(d->cmd + 7, 0xB0u);
  for (t = 0; t < IDE_TIMEOUT; t++) {
    st = ide_inb(d->cmd + 7);
    if ((st & 0x80u) == 0u) {
      break;
    }
  }
  if ((st & 0x80u) != 0u) {
    return -1;
  }
  cl = ide_inb(d->cmd + 4);
  ch = ide_inb(d->cmd + 5);
  if (cl == 0xF4u && ch == 0x2Cu) {
    *failing = 1;
  } else if (cl == 0x4Fu && ch == 0xC2u) {
    *failing = 0;
  } else {
    return -1;
  }
  return 0;
}

static int ide_blk_smart(void *ctx, blk_smart_t *out) {
  ide_drive_t *d = (ide_drive_t *)ctx;
  UINT16 buf[256];
  UINT8  thresholds[256];
  int    have_thr;
  int    failing = 0;
  UINT32 i;

  if (d == NULL || out == NULL) {
    return BLK_SMART_RC_ERROR;
  }
  smart_reset(out);
  out->kind = BLK_SMART_KIND_ATA;
  for (i = 0; i + 1u < (UINT32)sizeof(out->model) && d->model[i] != '\0'; i++) {
    out->model[i] = d->model[i];
  }
  for (i = 0; i + 1u < (UINT32)sizeof(out->serial) && d->serial[i] != '\0'; i++) {
    out->serial[i] = d->serial[i];
  }
  if (!d->smart_capable) {
    return BLK_SMART_RC_UNSUPPORTED;
  }
  if (ide_lock(d) != 0) {
    return BLK_SMART_RC_ERROR;
  }
  have_thr = (ide_smart_read_data(d, 0xD1u, buf) == 0);
  if (have_thr) {
    smart_parse_ata_thresholds((const UINT8 *)buf, thresholds);
  }
  if (ide_smart_read_data(d, 0xD0u, buf) != 0) {
    ide_unlock(d);
    return BLK_SMART_RC_ERROR;
  }
  smart_parse_ata_data((const UINT8 *)buf, have_thr ? thresholds : NULL, out);
  if (ide_smart_return_status(d, &failing) == 0) {
    smart_apply_ata_return_status(failing, out);
  }
  ide_unlock(d);
  return BLK_SMART_RC_OK;
}

/* ---- probe ------------------------------------------------------------ */

int ide_init(void) {
  pci_dev_t devs[PCI_MAX_DEVICES];
  int       count;
  int       i;

  if (g_inited) {
    return g_ndrives;
  }
  g_inited = 1;
  count = pci_scan(devs, PCI_MAX_DEVICES);
  if (count < 0) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    pci_dev_t *d = &devs[i];
    int        ch, drv;

    if (d->class_code != 0x01u ||
        (d->subclass != 0x01u && d->subclass != 0x05u)) {
      continue;                                    /* not IDE/ATAPI */
    }
    {
      int legacy0 = (d->prog_if & 0x01u) == 0u;
      int legacy1 = (d->prog_if & 0x04u) == 0u;

      g_ch[0].cmd = (UINT16)(legacy0 ? 0x1F0u : (d->bar[0] & ~3u));
      g_ch[0].ctl = (UINT16)(legacy0 ? 0x3F6u : (d->bar[1] & ~3u));
      g_ch[1].cmd = (UINT16)(legacy1 ? 0x170u : (d->bar[2] & ~3u));
      g_ch[1].ctl = (UINT16)(legacy1 ? 0x376u : (d->bar[3] & ~3u));
    }
    for (ch = 0; ch < 2; ch++) {
      for (drv = 0; drv < 2; drv++) {
        UINT16      id[256];
        ide_drive_t *idv;

        if (ide_identify(&g_ch[ch], (UINT8)drv, id) != 0) {
          continue;
        }
        if (g_ndrives >= 4) {
          break;
        }
        idv = &g_drives[g_ndrives];
        idv->cmd    = g_ch[ch].cmd;
        idv->ctl    = g_ch[ch].ctl;
        idv->drv    = (UINT8)drv;
        idv->lba48  = (id[83] & (1u << 10)) ? 1 : 0;
        smart_parse_ata_identify(id, idv->model, (UINT32)sizeof(idv->model),
                                 idv->serial, (UINT32)sizeof(idv->serial));
        idv->smart_capable = ((id[82] & 1u) != 0u || (id[85] & 1u) != 0u ||
                              (id[87] & 1u) != 0u) ? 1 : 0;
        if (idv->lba48) {
          idv->sectors = (UINT64)id[100] | ((UINT64)id[101] << 16) |
                         ((UINT64)id[102] << 32) | ((UINT64)id[103] << 48);
        } else {
          idv->sectors = (UINT64)id[60] | ((UINT64)id[61] << 16);
        }
        if (idv->sectors == 0) {
          continue;
        }
        idv->name[0] = 'i'; idv->name[1] = 'd'; idv->name[2] = 'e';
        idv->name[3] = (char)('0' + g_ndrives);
        idv->name[4] = '\0';
        idv->dev.name         = idv->name;
        idv->dev.sector_count = idv->sectors;
        idv->dev.block_size   = 512;
        idv->dev.flags        = 0;
        idv->dev.ctx          = idv;
        idv->dev.read         = ide_blk_read;
        idv->dev.write        = ide_blk_write;
        idv->dev.flush        = ide_blk_flush;
        idv->dev.powerdown    = ide_blk_powerdown;
        idv->dev.power_state  = ide_blk_power_state;
        idv->dev.smart        = ide_blk_smart;
        idv->dev.power_irq_safe = 1;
        if (blkdev_register(&idv->dev) < 0) {
          continue;
        }
        kputs("[IDE] disk ");
        kputs(idv->name);
        kputs(" capacity ");
        kputs_hex(idv->sectors);
        kputs(" sectors, lba48=");
        kputs_hex((UINT64)idv->lba48);
        kputs("\n");
        g_ndrives++;
      }
    }
    break;                                         /* only one IDE controller */
  }
  return g_ndrives;
}
