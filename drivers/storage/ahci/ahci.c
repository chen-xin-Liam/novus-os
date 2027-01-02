#include "ahci.h"
#include "../smart.h"
#include "novus/block.h"
#include "irq.h"
#include "kernel.h"
#include "mm.h"
#include "pci.h"
#include "pmm.h"
#include <stddef.h>

#define AHCI_MAX_PORTS 16
#define AHCI_DATA_PAGES 16u
#define AHCI_DATA_BYTES (AHCI_DATA_PAGES * 4096u)
#define AHCI_TIMEOUT 10000000u
#define AHCI_PCI_CLASS 0x01u
#define AHCI_PCI_SUBCLASS 0x06u
#define AHCI_PCI_PROGIF 0x01u
#define AHCI_GHC 0x04u
#define AHCI_PI 0x0Cu
#define AHCI_PORT_BASE 0x100u
#define AHCI_PORT_STRIDE 0x80u
#define AHCI_PXCLB 0x00u
#define AHCI_PXCLBU 0x04u
#define AHCI_PXFB 0x08u
#define AHCI_PXFBU 0x0Cu
#define AHCI_PXIS 0x10u
#define AHCI_PXSERR 0x30u
#define AHCI_PXCMD 0x18u
#define AHCI_PXTFD 0x20u
#define AHCI_PXSSTS 0x28u
#define AHCI_PXSCTL 0x2Cu
#define AHCI_PXCI 0x38u
#define AHCI_GHC_HR 0x00000001u
#define AHCI_GHC_AE 0x80000000u
#define AHCI_CMD_ST 0x00000001u
#define AHCI_CMD_FRE 0x00000010u
#define AHCI_CMD_FR 0x00004000u
#define AHCI_CMD_CR 0x00008000u
#define AHCI_TFD_BSY 0x00000080u
#define AHCI_TFD_DRQ 0x00000008u
#define AHCI_TFD_ERR 0x00000001u
#define AHCI_IS_TFES 0x40000000u
/* PxSERR.DIAG bits that are normal events, not a broken link: X ("device
 * saw a COMINIT from the host", set by every reset we issue) and P ("the
 * device became ready", set on hotplug and after a reset). */
#define AHCI_SERR_DIAG_X 0x04000000u
#define AHCI_SERR_DIAG_P 0x00000001u
#define AHCI_SSTS_DET_MASK 0x0000000Fu
#define AHCI_SSTS_IPM_MASK 0x00000F00u
#define AHCI_SSTS_ACTIVE 0x00000103u
#define AHCI_CMD_IDENTIFY 0xECu
#define AHCI_CMD_READ_DMA_EXT 0x25u
#define AHCI_CMD_WRITE_DMA_EXT 0x35u
#define AHCI_CMD_READ_DMA     0x28u
#define AHCI_CMD_WRITE_DMA    0x2Au
#define AHCI_CMD_FLUSH_EXT 0xEAu
#define AHCI_CMD_FLUSH 0xE7u
#define AHCI_CMD_STANDBY_IMM 0xE0u
#define AHCI_PXSIG 0x24u
/* Received FIS area layout (AHCI 1.3 4.2.1): the D2H Register FIS lives at
 * offset 0x40, after DMA Setup (0x00) and PIO Setup (0x20). */
#define AHCI_FIS_D2H_OFFSET 0x40u
#define AHCI_FIS_LEN 20u
#define AHCI_CMD_SMART 0xB0u
#define AHCI_SMART_READ_DATA 0xD0u
#define AHCI_SMART_READ_THRESH 0xD1u
#define AHCI_SMART_RETURN_STATUS 0xDAu

/* PxSIG (AHCI 1.3 3.3.9) says what answered on the link, and it is the only
 * thing that does: the DET bits only claim "something is there". Only 0x101 is
 * an ATA disk. */
#define AHCI_SIG_ATA   0x00000101u
#define AHCI_SIG_ATAPI 0xEB140101u
#define AHCI_SIG_SEMB  0xC33C0101u
#define AHCI_SIG_PM    0x96690101u
#define AHCI_SIGK_ATA   0
#define AHCI_SIGK_ATAPI 1
#define AHCI_SIGK_SEMB  2
#define AHCI_SIGK_PM    3
#define AHCI_SIGK_ODD   4

typedef struct {
  UINT32 dba;
  UINT32 dbau;
  UINT32 reserved;
  UINT32 dbc;
} ahci_prdt_t;

typedef struct {
  UINT8 cfis[64];
  UINT8 acmd[16];
  UINT8 reserved[48];
  ahci_prdt_t prdt[1];
} ahci_cmd_table_t;

typedef struct {
  UINT16 flags;
  UINT16 prdtl;
  volatile UINT32 prdbc;
  UINT32 ctba;
  UINT32 ctbau;
  UINT32 reserved[4];
} ahci_cmd_header_t;

typedef struct {
  UINT64 cl_phys;
  UINT64 fis_phys;
  UINT64 table_phys;
  UINT64 data_phys;
  ahci_cmd_header_t *headers;
  ahci_cmd_table_t *table;
  UINT8 *data;
  volatile UINT32 *regs;
  UINT32 block_size;
  UINT32 sectors_per_block;
  UINT64 block_count;
  int lba48;
  int smart_capable;
  char model[24];
  char serial[16];
  volatile int locked;
  /* Where the current holder took the lock, so a leak names its caller
   * instead of only the victim. */
  UINT64 lock_ra;
  blkdev_t dev;
  char name[8];
} ahci_port_t;

static ahci_port_t ahci_ports[AHCI_MAX_PORTS];
static UINTN ahci_port_count;
/* One diagnostic line per port per boot, so a failing command does not flood
 * the serial log on every retry of the transfer loop. */
static UINT32 ahci_reported;

static volatile UINT32 *ahci_reg(volatile UINT32 *base, UINT32 offset) {
  return (volatile UINT32 *)((volatile UINT8 *)base + offset);
}

static UINT32 ahci_read(volatile UINT32 *base, UINT32 offset) {
  return *ahci_reg(base, offset);
}

static void ahci_write(volatile UINT32 *base, UINT32 offset, UINT32 value) {
  *ahci_reg(base, offset) = value;
}

static int ahci_wait_clear(volatile UINT32 *reg, UINT32 mask) {
  UINT32 i;
  for (i = 0; i < AHCI_TIMEOUT; i++) {
    if ((*reg & mask) == 0) {
      return 0;
    }
  }
  return -1;
}

static int ahci_dma_addr_ok(UINT64 phys, UINT64 bytes) {
  /* This driver deliberately keeps every DMA range below 4 GiB.
   * The check covers the entire buffer, not just its first address,
   * so none of the programmed command structures can cross the limit. */
  return phys != 0 && phys < 0x100000000ULL &&
         bytes <= 0x100000000ULL - phys;
}

static void ahci_release_port(ahci_port_t *p) {
  if (p->data_phys != 0) {
    pmm_free_contig((void *)(UINTN)p->data_phys, AHCI_DATA_PAGES);
  }
  if (p->table_phys != 0) {
    pmm_free_page((void *)(UINTN)p->table_phys);
  }
  if (p->fis_phys != 0) {
    pmm_free_page((void *)(UINTN)p->fis_phys);
  }
  if (p->cl_phys != 0) {
    pmm_free_page((void *)(UINTN)p->cl_phys);
  }
  memset(p, 0, sizeof(*p));
}

static int ahci_alloc_port(ahci_port_t *p) {
  p->cl_phys = (UINT64)(UINTN)pmm_alloc_contig(1);
  p->fis_phys = (UINT64)(UINTN)pmm_alloc_contig(1);
  p->table_phys = (UINT64)(UINTN)pmm_alloc_contig(1);
  p->data_phys = (UINT64)(UINTN)pmm_alloc_contig(AHCI_DATA_PAGES);
  if (!ahci_dma_addr_ok(p->cl_phys, 4096) ||
      !ahci_dma_addr_ok(p->fis_phys, 4096) ||
      !ahci_dma_addr_ok(p->table_phys, 4096) ||
      !ahci_dma_addr_ok(p->data_phys, AHCI_DATA_BYTES)) {
    ahci_release_port(p);
    return -1;
  }
  p->headers = (ahci_cmd_header_t *)phys_to_virt(p->cl_phys);
  p->table = (ahci_cmd_table_t *)phys_to_virt(p->table_phys);
  p->data = (UINT8 *)phys_to_virt(p->data_phys);
  memset(p->headers, 0, 4096);
  memset((void *)phys_to_virt(p->fis_phys), 0, 4096);
  memset(p->table, 0, 4096);
  return 0;
}

static int ahci_stop_engine(volatile UINT32 *regs) {
  /* Stop command issue first, then wait until hardware has left the
   * command-list engine before disabling FIS reception. Callers can
   * replace the DMA base registers only after both engines have stopped. */
  UINT32 cmd = ahci_read(regs, AHCI_PXCMD);
  cmd &= ~AHCI_CMD_ST;
  ahci_write(regs, AHCI_PXCMD, cmd);
  if (ahci_wait_clear(ahci_reg(regs, AHCI_PXCMD), AHCI_CMD_CR) != 0) {
    return -1;
  }
  cmd &= ~AHCI_CMD_FRE;
  ahci_write(regs, AHCI_PXCMD, cmd);
  return ahci_wait_clear(ahci_reg(regs, AHCI_PXCMD), AHCI_CMD_FR);
}

static void ahci_start_engine(volatile UINT32 *regs) {
  ahci_write(regs, AHCI_PXCMD,
             ahci_read(regs, AHCI_PXCMD) | AHCI_CMD_FRE);
  ahci_write(regs, AHCI_PXCMD,
             ahci_read(regs, AHCI_PXCMD) | AHCI_CMD_ST);
}

/* Put a port back in service after a command wedged it.
 *
 * A drive that stops answering leaves PxTFD.BSY set and PxCI bit 0 still
 * marked in flight. Every later ahci_issue() then waits for BSY to drop
 * before it even builds its command, so the port times out for the rest of
 * the session: the log shows one "cmd ... failed" and the disk is simply
 * gone, which is what a real laptop does after a spin-up hiccup or a dock
 * being pulled. Nothing in the driver ever told the HBA to reset the link,
 * so the only way out was a reboot.
 *
 * AHCI 1.3 10.4.2: stop the command engine, hold the link in reset
 * (PxSCTL.DET = 1), release it, wait for DET = 3, clear the latched status,
 * start the engine again. The buffers (command list, FIS area, command
 * table) stay where they are; the next command re-issues IDENTIFY if the
 * caller wants the geometry again.
 *
 * Returns 0 only when the link came back and the engine is running. */
#define AHCI_RESET_SPIN (AHCI_TIMEOUT / 1000u)

static int ahci_port_recover(ahci_port_t *p) {
  volatile UINT32 *regs = p->regs;
  UINT32 i;
  UINT32 ssts = 0;

  if (ahci_stop_engine(regs) != 0) {
    return -1; /* the HBA itself is not answering: no sequence can help */
  }
  /* Drop the error state left by the failed command before the reset, or the
   * D2H FIS that arrives after it inherits bits that are not its own. */
  ahci_write(regs, AHCI_PXIS, 0xFFFFFFFFu);
  ahci_write(regs, AHCI_PXSERR, 0xFFFFFFFFu);

  /* DET = 1 holds the link in reset. The spec asks for at least 1 ms; the
   * MMIO read loop is the only clock this driver has inside a syscall. */
  ahci_write(regs, AHCI_PXSCTL, (ahci_read(regs, AHCI_PXSCTL) & ~0xFu) | 1u);
  for (i = 0; i < AHCI_RESET_SPIN; i++) {
    if ((ahci_read(regs, AHCI_PXSSTS) & AHCI_SSTS_DET_MASK) == 1u) {
      break;
    }
  }
  ahci_write(regs, AHCI_PXSCTL, ahci_read(regs, AHCI_PXSCTL) & ~0xFu);

  for (i = 0; i < AHCI_RESET_SPIN; i++) {
    ssts = ahci_read(regs, AHCI_PXSSTS);
    if ((ssts & AHCI_SSTS_DET_MASK) == 3u &&
        (ssts & AHCI_SSTS_IPM_MASK) == 0x100u) {
      break;
    }
  }
  /* The reset itself latches status bits; clear them before reporting. */
  ahci_write(regs, AHCI_PXIS, 0xFFFFFFFFu);
  ahci_write(regs, AHCI_PXSERR, 0xFFFFFFFFu);
  if ((ssts & AHCI_SSTS_DET_MASK) != 3u ||
      (ssts & AHCI_SSTS_IPM_MASK) != 0x100u) {
    return -1; /* nothing trained: leave the engine stopped, caller sees -1 */
  }
  ahci_start_engine(regs);
  return 0;
}

/* Fill the 16-byte command FIS of a command.
 *
 * The LBA moves through two different layouts depending on whether the
 * command is one of the 48-bit forms:
 *
 * - 28-bit commands (READ/WRITE DMA, IDENTIFY, the flush and standby
 *   forms) carry LBA[23:0] in bytes 4-6 and the top four bits, LBA[27:24],
 *   in the low nibble of the device register (byte 7). That nibble is not
 *   decoration: a drive only ever sees 28 bits of address, so a command
 *   without it addresses LBA & 0xFFFFFF, which on a disk larger than 8 GiB
 *   is a different sector than the caller asked for - silently, with no
 *   error bit anywhere. Bytes 8-10 are the high-order feature/count
 *   registers and must stay zero for these commands.
 * - 48-bit commands (the *EXT forms) carry LBA[23:0] in bytes 4-6 and
 *   LBA[47:24] in bytes 8-10; the device nibble is the fixed LBA bit only.
 *
 * `lba48` says which of the two the caller issued. Kept out of ahci_issue
 * so a host test can check the bytes without an emulated HBA. */
static void ahci_build_cfis(UINT8 *fis, UINT8 command, UINT64 lba,
                            UINT16 count, int lba48) {
  memset(fis, 0, 16);
  fis[0] = 0x27; /* host-to-device register FIS */
  fis[1] = 1u << 7;
  fis[2] = command;
  fis[4] = (UINT8)lba;
  fis[5] = (UINT8)(lba >> 8);
  fis[6] = (UINT8)(lba >> 16);
  fis[7] = 1u << 6; /* LBA addressing */
  if (lba48) {
    fis[8] = (UINT8)(lba >> 24);
    fis[9] = (UINT8)(lba >> 32);
    fis[10] = (UINT8)(lba >> 40);
  } else {
    fis[7] |= (UINT8)((lba >> 24) & 0x0Fu);
  }
  fis[12] = (UINT8)count;
  fis[13] = (UINT8)(count >> 8);
}

/* Build the H2D FIS of an ATA SMART command (0xB0). The SMART subcommand
 * rides in Features, the sector count in byte 12, and the magic cylinder
 * pair 0x4F/0xC2 in LBA Mid/High. Device/Head follows the ATA SMART table:
 * bit7=1, bit5=1, drive select D=0, bit6 clear (0xA0). */
static void ahci_build_smart_fis(UINT8 *fis, UINT8 feature, UINT8 sector_count,
                                 UINT8 lba_low, UINT8 lba_mid,
                                 UINT8 lba_high) {
  memset(fis, 0, 16);
  fis[0] = 0x27; /* host-to-device register FIS */
  fis[1] = 0x80;
  fis[2] = AHCI_CMD_SMART;
  fis[3] = feature;
  fis[4] = lba_low;
  fis[5] = lba_mid;
  fis[6] = lba_high;
  fis[7] = 0xA0;
  fis[12] = sector_count;
}

/* Issue one command with a caller-built FIS. `result_fis` (when non-NULL)
 * receives the 20-byte D2H Register FIS from the received-FIS area after
 * completion, which ATA SMART RETURN STATUS uses to return 4F/C2 or F4/2C
 * in the cylinder registers. `quiet` suppresses the one-shot failure log. */
static int ahci_issue_fis(ahci_port_t *p, const UINT8 *fis_in,
                          UINT8 command, UINT32 bytes, int write,
                          UINT8 *result_fis, int quiet) {
  ahci_cmd_header_t *header = &p->headers[0];
  UINT8 *fis = p->table->cfis;
  UINT32 tfd;
  UINT32 i;

  for (i = 0; i < AHCI_TIMEOUT; i++) {
    tfd = ahci_read(p->regs, AHCI_PXTFD);
    if ((tfd & (AHCI_TFD_BSY | AHCI_TFD_DRQ)) == 0) {
      break;
    }
  }
  if (i == AHCI_TIMEOUT) {
    /* BSY never dropped before this command was even built, so the port is
     * wedged rather than busy. Reset the link and give the command one try:
     * the alternative was that every later request failed forever. */
    if (ahci_port_recover(p) != 0) {
      return -1;
    }
  }

  memset(p->table, 0, sizeof(*p->table));
  memset(header, 0, sizeof(*header));
  header->flags = (UINT16)(5u | (write ? 1u << 6 : 0));
  header->ctba = (UINT32)p->table_phys;
  header->ctbau = (UINT32)(p->table_phys >> 32);
  if (bytes != 0u) {
    /* Data commands carry one PRD covering the whole transfer. A command
     * with no data phase (FLUSH CACHE) leaves prdtl zero, as the memset
     * above set it: a PRD there would describe bytes the drive is not
     * going to move, and some controllers fault on the mismatch. */
    header->prdtl = 1;
    p->table->prdt[0].dba = (UINT32)p->data_phys;
    p->table->prdt[0].dbau = (UINT32)(p->data_phys >> 32);
    p->table->prdt[0].dbc = (bytes - 1u) & 0x003FFFFFu;
  }

  /* The single command slot and shared data page are reused for every
   * request, so callers serialize access to this port. Publish the filled
   * command before setting PxCI, which hands it to the controller. */
  memcpy(fis, fis_in, 16);

  __sync_synchronize();
  ahci_write(p->regs, AHCI_PXIS, 0xFFFFFFFFu);
  ahci_write(p->regs, AHCI_PXCI, 1u);
  for (i = 0; i < AHCI_TIMEOUT; i++) {
    UINT32 is = ahci_read(p->regs, AHCI_PXIS);
    if ((is & AHCI_IS_TFES) != 0) {
      goto fail;
    }
    if ((ahci_read(p->regs, AHCI_PXCI) & 1u) == 0) {
      __sync_synchronize();
      if ((ahci_read(p->regs, AHCI_PXTFD) & AHCI_TFD_ERR) != 0) {
        /* SMART RETURN STATUS may flag ERR while still placing the
         * verdict in the D2H cylinder registers; callers that asked for
         * the FIS inspect it themselves instead of losing the answer. */
        if (result_fis == NULL) {
          goto fail;
        }
      }
      if (result_fis != NULL) {
        const UINT8 *d2h =
            (const UINT8 *)phys_to_virt(p->fis_phys) + AHCI_FIS_D2H_OFFSET;
        memcpy(result_fis, d2h, AHCI_FIS_LEN);
      }
      return 0;
    }
  }
fail:
  /* First few failures only: probing empty ports aborts IDENTIFY on each of
   * them, and that must not hide the interesting command. */
  if (!quiet && ahci_reported < 8u) {
    ahci_reported++;
    kputs("[AHCI] port ");
    kputs_hex((UINT64)(p - &ahci_ports[0]));
    kputs(" cmd ");
    kputs_hex((UINT64)command);
    kputs(" failed is ");
    kputs_hex((UINT64)ahci_read(p->regs, AHCI_PXIS));
    kputs(" tfd ");
    kputs_hex((UINT64)ahci_read(p->regs, AHCI_PXTFD));
    kputs(" serr ");
    kputs_hex((UINT64)ahci_read(p->regs, AHCI_PXSERR));
    kputs("\n");
  }
  /* A drive that answers with ABRT clears PxCI and sets no link error: that
   * port is fine and must not be reset, or probing an ATAPI/odd port would
   * cost a COMRESET per command. Reset only when the port itself is stuck -
   * the command slot still marked in flight, BSY still set, or a link-level
   * error SERR keeps latched (DIAG.P/X are normal "the drive appeared"
   * bits and do not mean the link is broken). */
  {
    UINT32 serr = ahci_read(p->regs, AHCI_PXSERR);
    UINT32 ci = ahci_read(p->regs, AHCI_PXCI) & 1u;
    UINT32 bsy = ahci_read(p->regs, AHCI_PXTFD) & AHCI_TFD_BSY;

    if (ci != 0u || bsy != 0u ||
        (serr & ~(AHCI_SERR_DIAG_P | AHCI_SERR_DIAG_X)) != 0u) {
      (void)ahci_port_recover(p);
    }
  }
  return -1;
}

static int ahci_issue(ahci_port_t *p, UINT8 command, UINT64 lba,
                      UINT16 count, UINT32 bytes, int write, int lba48) {
  UINT8 fis[16];

  ahci_build_cfis(fis, command, lba, count, lba48);
  return ahci_issue_fis(p, fis, command, bytes, write, NULL, 0);
}

static int ahci_identify(ahci_port_t *p) {
  UINT16 *id = (UINT16 *)p->data;
  UINT32 logical_bytes = BLKDEV_SECTOR_SIZE;
  UINT64 blocks;

  if (ahci_issue(p, AHCI_CMD_IDENTIFY, 0, 1, 512, 0, 0) != 0) {
    return -1;
  }
  smart_parse_ata_identify(id, p->model, (UINT32)sizeof(p->model),
                           p->serial, (UINT32)sizeof(p->serial));
  /* IDENTIFY word 82 bit0 advertises the SMART feature set; word 85 says
   * it is enabled, word 87 covers SMART self-test capable devices. */
  p->smart_capable = ((id[82] & 1u) != 0u || (id[85] & 1u) != 0u ||
                      (id[87] & 1u) != 0u) ? 1 : 0;
  if ((id[83] & (1u << 10)) != 0) {
    p->lba48 = 1;
    blocks = (UINT64)id[100] | ((UINT64)id[101] << 16) |
             ((UINT64)id[102] << 32) | ((UINT64)id[103] << 48);
  } else {
    blocks = (UINT64)id[60] | ((UINT64)id[61] << 16);
  }
  if (blocks == 0) {
    return -1;
  }
  if ((id[106] & 0xC000u) == 0x4000u && (id[106] & (1u << 12)) != 0) {
    UINT32 words = (UINT32)id[117] | ((UINT32)id[118] << 16);
    if (words > 0 && words <= BLKDEV_BLOCK_MAX / 2) {
      logical_bytes = words * 2u;
    }
  }
  if (logical_bytes < BLKDEV_SECTOR_SIZE ||
      logical_bytes > BLKDEV_BLOCK_MAX ||
      logical_bytes % BLKDEV_SECTOR_SIZE != 0) {
    return -1;
  }
  p->block_size = logical_bytes;
  p->sectors_per_block = logical_bytes / BLKDEV_SECTOR_SIZE;
  p->block_count = blocks;
  return 0;
}

static int ahci_read_blocks(ahci_port_t *p, UINT64 lba, UINT16 count) {
  UINT32 bytes = (UINT32)count * p->block_size;

  /* A 28-bit drive rejects the EXT command even though IDENTIFY succeeded.
   * Keep the LBA inside the 28-bit range the command can name; the top four
   * of those 28 bits ride in the device register, which ahci_build_cfis()
   * fills in for this form. */
  if (p->lba48 == 0u) {
    if (lba > 0x0FFFFFFFu || count > 0x100u) {
      return -1;
    }
    return ahci_issue(p, AHCI_CMD_READ_DMA, lba, count, bytes, 0, 0);
  }
  return ahci_issue(p, AHCI_CMD_READ_DMA_EXT, lba, count, bytes, 0, 1);
}

static int ahci_write_blocks(ahci_port_t *p, UINT64 lba, UINT16 count) {
  UINT32 bytes = (UINT32)count * p->block_size;

  if (p->lba48 == 0u) {
    if (lba > 0x0FFFFFFFu || count > 0x100u) {
      return -1;
    }
    return ahci_issue(p, AHCI_CMD_WRITE_DMA, lba, count, bytes, 1, 0);
  }
  return ahci_issue(p, AHCI_CMD_WRITE_DMA_EXT, lba, count, bytes, 1, 1);
}

static int ahci_lock(ahci_port_t *p) {
  UINT32 i;
  UINT64 caller = (UINT64)(UINTN)__builtin_return_address(0);

  for (i = 0; i < AHCI_TIMEOUT; i++) {
    if (__sync_lock_test_and_set(&p->locked, 1) == 0) {
      p->lock_ra = caller;
      return 0;
    }
  }
  if (ahci_reported < 8u) {
    ahci_reported++;
    kputs("[AHCI] port ");
    kputs_hex((UINT64)(p - &ahci_ports[0]));
    kputs(" lock busy, a transfer never released it (held by 0x");
    kputs_hex(p->lock_ra);
    kputs(", wanted by 0x");
    kputs_hex(caller);
    kputs(")\n");
  }
  return -1;
}

static void ahci_unlock(ahci_port_t *p) {
  __sync_lock_release(&p->locked);
}

static int ahci_xfer_inner(ahci_port_t *p, UINT64 sector, UINTN count,
                           void *buffer, int write) {
  UINT8 *user;
  UINT32 spb;
  UINT32 block_bytes;

  if (p == NULL || buffer == NULL) {
    return -1;
  }
  user = (UINT8 *)buffer;
  spb = p->sectors_per_block;
  block_bytes = p->block_size;
  if (count == 0 || spb == 0 || ahci_lock(p) != 0) {
    return -1;
  }
  while (count != 0) {
    UINT64 lba = sector / spb;
    UINT32 within = (UINT32)(sector % spb);
    UINTN chunk;
    UINT16 hw_count;
    UINT32 bytes;

    if (within != 0 || count < spb) {
      if (ahci_read_blocks(p, lba, 1) != 0) {
        ahci_unlock(p);
        return -1;
      }
      chunk = spb - within;
      if (chunk > count) {
        chunk = count;
      }
      if (write) {
        memcpy(p->data + within * BLKDEV_SECTOR_SIZE, user,
               chunk * BLKDEV_SECTOR_SIZE);
        if (ahci_write_blocks(p, lba, 1) != 0) {
          ahci_unlock(p);
          return -1;
        }
      } else {
        memcpy(user, p->data + within * BLKDEV_SECTOR_SIZE,
               chunk * BLKDEV_SECTOR_SIZE);
      }
    } else {
      UINTN max_blocks = AHCI_DATA_BYTES / block_bytes;
      UINTN blocks = count / spb;
      if (blocks > max_blocks) {
        blocks = max_blocks;
      }
      if (blocks > 128u) {
        blocks = 128u;
      }
      hw_count = (UINT16)blocks;
      bytes = (UINT32)blocks * block_bytes;
      chunk = blocks * spb;
      if (write) {
        memcpy(p->data, user, bytes);
        if (ahci_write_blocks(p, lba, hw_count) != 0) {
          ahci_unlock(p);
          return -1;
        }
      } else {
        if (ahci_read_blocks(p, lba, hw_count) != 0) {
          ahci_unlock(p);
          return -1;
        }
        memcpy(user, p->data, bytes);
      }
    }
    sector += chunk;
    count -= chunk;
    user += chunk * BLKDEV_SECTOR_SIZE;
  }
  ahci_unlock(p);
  return 0;
}

/* A command sequence must run to its end once the port lock is taken.
 * The kernel-idle context is disposable: sched_enter_kidle() clears
 * g_current and builds a fresh frame, and sched_switch_frame() only saves a
 * frame when g_current is set, so a timer that takes the CPU away from a
 * half-finished transfer running in that context never comes back to it.
 * The port lock then stays set forever - which is what a first boot showed:
 * "[AHCI] lock busy, a transfer never released it" right after the power
 * sweep ran in the idle context, and every later read of the inode table
 * failing, so the wizard could not create its account directory. Interrupts
 * stay off for the whole sequence; each command is bounded by AHCI_TIMEOUT
 * and by the 128-block cap in the caller, so this is a few milliseconds. */
static int ahci_xfer(ahci_port_t *p, UINT64 sector, UINTN count,
                     void *buffer, int write) {
  UINT64 saved = irq_save();
  int rc = ahci_xfer_inner(p, sector, count, buffer, write);

  irq_restore(saved);
  return rc;
}

static int ahci_blk_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  return ahci_xfer((ahci_port_t *)ctx, sector, count, buf, 0);
}

static int ahci_blk_write(void *ctx, UINT64 sector, UINTN count,
                          const void *buf) {
  return ahci_xfer((ahci_port_t *)ctx, sector, count, (void *)buf, 1);
}

static int ahci_blk_flush(void *ctx) {
  ahci_port_t *p = (ahci_port_t *)ctx;
  UINT64 saved;
  int rc;

  if (p == NULL) {
    return -1;
  }
  saved = irq_save();
  if (ahci_lock(p) != 0) {
    irq_restore(saved);
    return -1;
  }
  /* FLUSH CACHE EXT drains the drive's write cache for the whole device, so
   * LBA and count stay zero and the command has no data phase. Devices that
   * do not advertise LBA48 fall back to the 28-bit form. */
  rc = ahci_issue(p, p->lba48 ? AHCI_CMD_FLUSH_EXT : AHCI_CMD_FLUSH,
                  0, 0, 0, 0, p->lba48);
  ahci_unlock(p);
  irq_restore(saved);
  return rc;
}

/* STANDBY IMMEDIATE (0xE0) unloads the heads and stops the spindle now,
 * with no LBA and no data phase. A drive that supports the command
 * reports completion once the platter is at rest; one that does not
 * (most solid-state SATA devices) leaves it a no-op that still completes
 * cleanly. The next read or write spins the drive back up by itself, so
 * no explicit wake-up is needed anywhere above this. */
static int ahci_blk_powerdown(void *ctx) {
  ahci_port_t *p = (ahci_port_t *)ctx;
  UINT64 saved;
  int rc;

  if (p == NULL) {
    return -1;
  }
  saved = irq_save();
  if (ahci_lock(p) != 0) {
    irq_restore(saved);
    return -1;
  }
  rc = ahci_issue(p, AHCI_CMD_STANDBY_IMM, 0, 0, 0, 0, 0);
  ahci_unlock(p);
  irq_restore(saved);
  return rc;
}

/* CHECK POWER MODE is a PIO-data command, and AHCI only moves data through
 * a PRDT/DMA engine: issuing it here would complete with no transfer and
 * leave the previous DRQ buffer as if it were the answer. The block layer
 * therefore reports UNKNOWN for an AHCI drive rather than a state nobody
 * can vouch for. */

/* Issue one SMART subcommand with a 512-byte data-in phase. Caller holds
 * the port lock and IRQs are disabled. */
static int ahci_smart_read_sector(ahci_port_t *p, UINT8 feature) {
  UINT8 fis[16];

  ahci_build_smart_fis(fis, feature, 1u, 1u, 0x4Fu, 0xC2u);
  memset(p->data, 0, 512u);
  return ahci_issue_fis(p, fis, AHCI_CMD_SMART, 512u, 0, NULL, 1);
}

static int ahci_smart_return_status(ahci_port_t *p, UINT8 *rfis) {
  UINT8 fis[16];

  ahci_build_smart_fis(fis, AHCI_SMART_RETURN_STATUS, 0u, 0u,
                       0x4Fu, 0xC2u);
  return ahci_issue_fis(p, fis, AHCI_CMD_SMART, 0u, 0, rfis, 1);
}

/* Read ATA SMART health through AHCI. READ DATA provides the attributes,
 * READ THRESHOLDS lets prefailure attributes be compared with their
 * normalized thresholds, and RETURN STATUS confirms the drive's own
 * threshold-exceeded verdict in the D2H FIS cylinder registers. */
static int ahci_blk_smart(void *ctx, blk_smart_t *out) {
  ahci_port_t *p = (ahci_port_t *)ctx;
  UINT64 saved;
  UINT8 thresholds[256];
  UINT8 rfis[AHCI_FIS_LEN];
  int have_thr;
  int rc;

  if (p == NULL || out == NULL) {
    return BLK_SMART_RC_ERROR;
  }
  smart_reset(out);
  out->kind = BLK_SMART_KIND_ATA;
  {
    UINT32 i;
    for (i = 0; i + 1u < (UINT32)sizeof(out->model) &&
                    p->model[i] != '\0'; i++) {
      out->model[i] = p->model[i];
    }
    for (i = 0; i + 1u < (UINT32)sizeof(out->serial) &&
                    p->serial[i] != '\0'; i++) {
      out->serial[i] = p->serial[i];
    }
  }
  if (!p->smart_capable) {
    return BLK_SMART_RC_UNSUPPORTED;
  }
  saved = irq_save();
  if (ahci_lock(p) != 0) {
    irq_restore(saved);
    return BLK_SMART_RC_ERROR;
  }
  have_thr = (ahci_smart_read_sector(p, AHCI_SMART_READ_THRESH) == 0);
  if (have_thr) {
    smart_parse_ata_thresholds(p->data, thresholds);
  }
  if (ahci_smart_read_sector(p, AHCI_SMART_READ_DATA) != 0) {
    ahci_unlock(p);
    irq_restore(saved);
    return BLK_SMART_RC_ERROR;
  }
  smart_parse_ata_data(p->data, have_thr ? thresholds : NULL, out);
  rc = ahci_smart_return_status(p, rfis);
  if (rc == 0) {
    /* D2H FIS bytes 5/6 are LBA Mid/High (Cylinder Low/High). */
    if (rfis[5] == 0xF4u && rfis[6] == 0x2Cu) {
      smart_apply_ata_return_status(1, out);
    } else if (rfis[5] == 0x4Fu && rfis[6] == 0xC2u) {
      smart_apply_ata_return_status(0, out);
    }
  }
  ahci_unlock(p);
  irq_restore(saved);
  return BLK_SMART_RC_OK;
}

/* Classify a port signature. Kept apart from the probe so the host test can
 * pin the table: everything except 0x101 must stay away from IDENTIFY. */
static int ahci_sig_kind(UINT32 sig) {
  if (sig == AHCI_SIG_ATA) {
    return AHCI_SIGK_ATA;
  }
  if (sig == AHCI_SIG_ATAPI) {
    return AHCI_SIGK_ATAPI;
  }
  if (sig == AHCI_SIG_SEMB) {
    return AHCI_SIGK_SEMB;
  }
  if (sig == AHCI_SIG_PM) {
    return AHCI_SIGK_PM;
  }
  return AHCI_SIGK_ODD;
}

static int ahci_port_init(volatile UINT32 *hba, UINT32 index,
                          UINT64 controller_id) {
  ahci_port_t *p;
  UINT32 offset = AHCI_PORT_BASE + index * AHCI_PORT_STRIDE;
  UINT32 ssts;

  if (ahci_port_count >= AHCI_MAX_PORTS) {
    return -1;
  }
  p = &ahci_ports[ahci_port_count];
  memset(p, 0, sizeof(*p));
  p->regs = (volatile UINT32 *)((volatile UINT8 *)hba + offset);
  ssts = ahci_read(p->regs, AHCI_PXSSTS);
  if ((ssts & AHCI_SSTS_DET_MASK) != 3u ||
      (ssts & AHCI_SSTS_IPM_MASK) != 0x100u) {
    /* The link may not have trained yet. Issue a COMRESET and re-poll rather
     * than silently dropping the port. */
    UINT32 i;
    UINT32 sctl = ahci_read(p->regs, AHCI_PXSCTL);

    ahci_write(p->regs, AHCI_PXSCTL, (sctl & ~0xFu) | 0x1u);
    for (i = 0; i < AHCI_TIMEOUT / 1000; i++) {
      if ((ahci_read(p->regs, AHCI_PXSSTS) & AHCI_SSTS_DET_MASK) == 1u) {
        break;
      }
    }
    ahci_write(p->regs, AHCI_PXSCTL, (sctl & ~0xFu) | 0x0u);
    for (i = 0; i < AHCI_TIMEOUT / 1000; i++) {
      ssts = ahci_read(p->regs, AHCI_PXSSTS);
      if ((ssts & AHCI_SSTS_DET_MASK) == 3u &&
          (ssts & AHCI_SSTS_IPM_MASK) == 0x100u) {
        break;
      }
    }
    if ((ssts & AHCI_SSTS_DET_MASK) != 3u ||
        (ssts & AHCI_SSTS_IPM_MASK) != 0x100u) {
      return 0;
    }
  }
  if (ahci_alloc_port(p) != 0 || ahci_stop_engine(p->regs) != 0) {
    ahci_release_port(p);
    return -1;
  }
  /* Install command-list and received-FIS DMA addresses with the port
   * engine quiescent; IDENTIFY is issued only after those buffers are
   * visible and the engine has been restarted. */
  ahci_write(p->regs, AHCI_PXCLB, (UINT32)p->cl_phys);
  ahci_write(p->regs, AHCI_PXCLBU, (UINT32)(p->cl_phys >> 32));
  ahci_write(p->regs, AHCI_PXFB, (UINT32)p->fis_phys);
  ahci_write(p->regs, AHCI_PXFBU, (UINT32)(p->fis_phys >> 32));
  ahci_write(p->regs, AHCI_PXIS, 0xFFFFFFFFu);
  ahci_write(p->regs, AHCI_PXSERR, 0xFFFFFFFFu);
  ahci_start_engine(p->regs);
  /* A trained link is not a disk. PxSIG names the device class, and a q35
   * machine with -drive if=ide puts the optical drive on port 1 as an ATAPI
   * device - which does not implement IDENTIFY DEVICE at all, so it aborts the
   * command (tfd error 0x04 ABRT) and every boot logged
   * "[AHCI] port 1 cmd 0xEC failed is 0x40000001 tfd 0x441" for a port that was
   * never a disk.
   *
   * The read has to come *after* the engine starts: the signature is loaded
   * from the D2H Register FIS the device sends to the FIS receive area, so
   * PxSIG reads 0xFFFFFFFF before PxCMD.ST (AHCI 1.3 3.3.9, "valid only when
   * PxCMD.ST is set"). Reading it earlier cost the disk: the very first build
   * of this check ran before ahci_start_engine() and skipped port 0 - the boot
   * came up with no block device at all. So the ordering is part of the fix.
   *
   * A signature nobody loaded (0 or a floating bus) is not evidence of a
   * non-disk: that case falls through to IDENTIFY, exactly as before, and a
   * failure there stays visible in the log. */
  {
    static UINT32 said;
    UINT32 sig = ahci_read(p->regs, AHCI_PXSIG);
    int    kind = ahci_sig_kind(sig);

    if (kind != AHCI_SIGK_ATA && kind != AHCI_SIGK_ODD) {
      UINT32 bit = 1u << (UINT32)kind;

      if ((said & bit) == 0u) {
        said |= bit;
        kputs("[AHCI] port ");
        kputs_hex((UINT64)index);
        if (kind == AHCI_SIGK_ATAPI) {
          kputs(": ATAPI device (no ATA block interface), skipped\n");
        } else if (kind == AHCI_SIGK_SEMB) {
          kputs(": enclosure management bridge, skipped\n");
        } else {
          kputs(": port multiplier, skipped\n");
        }
      }
      ahci_stop_engine(p->regs);
      ahci_release_port(p);
      return 0;
    }
  }
  if (ahci_identify(p) != 0) {
    ahci_stop_engine(p->regs);
    ahci_release_port(p);
    return -1;
  }
  p->dev.name = p->name;
  p->dev.sector_count = p->block_count * p->sectors_per_block;
  p->dev.block_size = p->block_size;
  p->dev.flags = 0;
  p->dev.ctx = p;
  p->dev.read = ahci_blk_read;
  p->dev.write = ahci_blk_write;
  p->dev.flush = ahci_blk_flush;
  p->dev.powerdown = ahci_blk_powerdown;
  p->dev.smart = ahci_blk_smart;
  p->dev.power_irq_safe = 1;
  p->name[0] = 'a'; p->name[1] = 'h'; p->name[2] = 'c'; p->name[3] = 'i';
  p->name[4] = (char)('0' + (ahci_port_count / 10));
  p->name[5] = (char)('0' + (ahci_port_count % 10));
  p->name[6] = '\0';
  if (blkdev_register(&p->dev) < 0) {
    ahci_stop_engine(p->regs);
    ahci_release_port(p);
    return -1;
  }
  {
    UINT8 sector[BLKDEV_SECTOR_SIZE];
    if (blkdev_read(&p->dev, 0, 1, sector) == 0) {
      kputs("[AHCI] LBA 0 DMA read PASS\n");
    } else {
      kputs("[AHCI] LBA 0 DMA read FAIL\n");
    }
  }
  ahci_port_count++;
  kputs("[AHCI] disk ");
  kputs(p->name);
  kputs(" controller ");
  kputs_hex(controller_id);
  kputs(" capacity ");
  kputs_hex(p->dev.sector_count);
  kputs(" sectors, block ");
  kputs_hex(p->block_size);
  kputs(" bytes\n");
  return 1;
}

int ahci_init(void) {
  pci_dev_t devices[PCI_MAX_DEVICES];
  int count;
  int found = 0;
  int i;

  count = pci_scan(devices, PCI_MAX_DEVICES);
  if (count < 0) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    pci_dev_t *d = &devices[i];
    UINT64 abar;
    volatile UINT32 *hba;
    UINT32 cap, pi, port;

    if (d->class_code != AHCI_PCI_CLASS ||
        d->subclass != AHCI_PCI_SUBCLASS ||
        d->prog_if != AHCI_PCI_PROGIF) {
      continue;
    }
    abar = d->bar64[5];
    if (abar == 0) {
      kputs("[AHCI] controller BAR5 unavailable\n");
      continue;
    }
    pci_enable_device(d);
    if (abar >= 0x100000000ULL) {
      void *m = mm_map_phys(abar, 0x100000, MM_MAP_UC);

      if (m == NULL) {
        kputs("[AHCI] controller BAR5 unmappable above 4 GiB\n");
        continue;
      }
      hba = (volatile UINT32 *)m;
    } else {
      hba = (volatile UINT32 *)(UINTN)abar;
    }
    cap = ahci_read(hba, 0x00);
    pi = ahci_read(hba, AHCI_PI);
    ahci_write(hba, AHCI_GHC, ahci_read(hba, AHCI_GHC) | AHCI_GHC_HR);
    if (ahci_wait_clear(ahci_reg(hba, AHCI_GHC), AHCI_GHC_HR) != 0) {
      kputs("[AHCI] controller reset timed out\n");
      continue;
    }
    ahci_write(hba, AHCI_GHC, ahci_read(hba, AHCI_GHC) | AHCI_GHC_AE);
    kputs("[AHCI] controller cap ");
    kputs_hex(cap);
    kputs(" ports ");
    kputs_hex(pi);
    kputs("\n");
    for (port = 0; port < 32u; port++) {
      if ((pi & (1u << port)) != 0) {
        int rc = ahci_port_init(hba, port, ((UINT64)d->bus << 16) |
                                ((UINT64)d->dev << 8) | d->func);
        if (rc > 0) {
          found++;
        }
      }
    }
  }
  return found;
}
