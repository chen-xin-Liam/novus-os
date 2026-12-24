/**
 * Novus OS - NVMe reference driver (admin + one I/O queue pair).
 */

#ifndef NOVUS_REF_NVME_H
#define NOVUS_REF_NVME_H

#include "ref_blk.h"

#define REF_NVME_REG_CAP 0x00u
#define REF_NVME_REG_VS 0x08u
#define REF_NVME_REG_CC 0x14u
#define REF_NVME_REG_CSTS 0x1Cu
#define REF_NVME_REG_AQA 0x24u
#define REF_NVME_REG_ASQ 0x28u
#define REF_NVME_REG_ACQ 0x30u
#define REF_NVME_DBELL_BASE 0x1000u

#define REF_NVME_CC_EN 0x00000001u
#define REF_NVME_CC_CSS 0x00000000u
#define REF_NVME_CC_MPS 0x00000020u /* 4 KiB page size */
#define REF_NVME_CSTS_RDY 0x00000001u

#define REF_NVME_OP_READ 0x02u
#define REF_NVME_OP_WRITE 0x01u
#define REF_NVME_OP_IDENTIFY 0x06u
#define REF_NVME_OP_CREATE_CQ 0x05u
#define REF_NVME_OP_CREATE_SQ 0x01u
#define REF_NVME_OP_DELETE_SQ 0x00u
#define REF_NVME_OP_DELETE_CQ 0x04u

#define REF_NVME_IDENTIFY_SIZE 4096u
#define REF_NVME_QUEUE_SIZE 8u
#define REF_NVME_PRPT_ENTRIES 64u
#define REF_NVME_MAX_XFER_BLOCKS 128u

typedef struct __attribute__((packed)) {
  UINT8  opcode;
  UINT8  flags;
  UINT16 cid;
  UINT32 nsid;
  UINT32 cdw2;
  UINT32 cdw3;
  UINT64 mptr;
  UINT64 prp1;
  UINT64 prp2;
  UINT32 cdw10;
  UINT32 cdw11;
  UINT32 cdw12;
  UINT32 cdw13;
  UINT32 cdw14;
  UINT32 cdw15;
} ref_nvme_sqe_t;

typedef struct __attribute__((packed)) {
  UINT32 cdw0;
  UINT16 sqhd;
  UINT16 sqid;
  UINT16 cid;
  UINT16 status; /* bit15 = phase, bits10:0 = status code */
  UINT32 cdw2;
  UINT32 cdw3;
} ref_nvme_cqe_t;

/* All buffers are caller-owned, physically contiguous and 64-byte aligned. */
typedef struct {
  ref_nvme_sqe_t admin_sq[REF_NVME_QUEUE_SIZE];
  ref_nvme_cqe_t admin_cq[REF_NVME_QUEUE_SIZE];
  ref_nvme_sqe_t io_sq[REF_NVME_QUEUE_SIZE];
  ref_nvme_cqe_t io_cq[REF_NVME_QUEUE_SIZE];
  UINT64         prp_list[REF_NVME_PRPT_ENTRIES];
  UINT8          identify[4096];
} ref_nvme_queues_t;

typedef struct {
  ref_io_t           io;
  UINT64             bar0;
  UINT32             doorbell_stride;
  UINT32             nsid;
  UINT32             block_size;
  UINT16             atail;
  UINT16             ahead;
  UINT16             itail;
  UINT16             ihead;
  UINT16             admin_phase;
  UINT16             io_phase;
  ref_nvme_queues_t *q;
  ref_blkdev_t       blkdev;
  BOOLEAN            present;
} ref_nvme_t;

ref_status_t ref_nvme_probe(ref_nvme_t *nvme, const ref_io_t *io,
                            UINT64 bar0, UINT32 nsid,
                            ref_nvme_queues_t *queues);
ref_status_t ref_nvme_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           UINT8 *buf);
ref_status_t ref_nvme_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                            const UINT8 *buf);

#endif /* NOVUS_REF_NVME_H */
