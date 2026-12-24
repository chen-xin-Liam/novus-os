/**
 * Novus OS - AHCI SATA reference driver (single-command-per-port engine).
 */

#ifndef NOVUS_REF_AHCI_H
#define NOVUS_REF_AHCI_H

#include "ref_blk.h"

#define REF_AHCI_HBA_CAP 0x00u
#define REF_AHCI_HBA_GHC 0x04u
#define REF_AHCI_HBA_IS 0x08u
#define REF_AHCI_HBA_PI 0x0Cu
#define REF_AHCI_PORT_BASE 0x100u
#define REF_AHCI_PORT_STRIDE 0x40u

#define REF_AHCI_GHC_AE 0x80000000u
#define REF_AHCI_GHC_HR 0x00000001u

#define REF_AHCI_PORT_CLB 0x00u
#define REF_AHCI_PORT_CLBU 0x04u
#define REF_AHCI_PORT_IS 0x10u
#define REF_AHCI_PORT_CMD 0x18u
#define REF_AHCI_PORT_TFD 0x20u
#define REF_AHCI_PORT_SIG 0x24u
#define REF_AHCI_PORT_SSTS 0x28u
#define REF_AHCI_PORT_SACT 0x34u
#define REF_AHCI_PORT_CI 0x38u

#define REF_AHCI_CMD_ST 0x00000001u
#define REF_AHCI_CMD_FER 0x00000004u
#define REF_AHCI_CMD_CR 0x00008000u
#define REF_AHCI_CMD_FR 0x00004000u

#define REF_AHCI_TFD_BSY 0x80u
#define REF_AHCI_TFD_DRQ 0x08u
#define REF_AHCI_TFD_ERR 0x01u

#define REF_AHCI_SSTS_DET_PRESENT 0x03u
#define REF_AHCI_SIG_SATA 0x00000101u
#define REF_AHCI_SIG_ATAPI 0xEB140101u

#define REF_AHCI_FIS_H2D 0x27u
#define REF_AHCI_CMD_READ_DMA_EXT 0x25u
#define REF_AHCI_CMD_WRITE_DMA_EXT 0x35u
#define REF_AHCI_CMD_IDENTIFY 0xECu

#define REF_AHCI_CMD_SLOTS 32u
#define REF_AHCI_PRDT_ENTRIES 8u

/* Caller-supplied, physically contiguous and 64-byte aligned DMA buffers. */
typedef struct {
  UINT8 *cmd_list;  /* 32 * 32 bytes */
  UINT8 *cmd_table; /* 256 bytes */
  UINT8 *identify;  /* 512 bytes */
} ref_ahci_dma_t;

typedef struct {
  ref_io_t       io;
  UINT64         hba_base;
  UINT64         port_base;
  UINT8          port;
  UINT8          model[41];
  ref_ahci_dma_t dma;
  ref_blkdev_t   blkdev;
  BOOLEAN        present;
} ref_ahci_t;

ref_status_t ref_ahci_probe_port(ref_ahci_t *ahci, const ref_io_t *io,
                                 UINT64 hba_base, UINT8 port,
                                 const ref_ahci_dma_t *dma);
ref_status_t ref_ahci_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           UINT8 *buf);
ref_status_t ref_ahci_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                            const UINT8 *buf);

#endif /* NOVUS_REF_AHCI_H */
