/**
 * Novus OS - NVMe driver (clean-room implementation).
 *
 * Sets up the admin queue and one I/O queue pair, identifies the namespace,
 * and submits read/write commands with PRP pointers and bounded completion
 * polling. Queue layouts follow the NVMe specification; no Linux source is
 * copied.
 */

#include "nvme.h"

#define REF_NVME_WAIT_SPINS 200000u
#define REF_NVME_IO_QID 1u

static UINT32 reg(const ref_nvme_t *n, UINT32 off) {
  return ref_mmio_read32(&n->io, n->bar0 + off);
}

static VOID reg_set(const ref_nvme_t *n, UINT32 off, UINT32 val) {
  ref_mmio_write32(&n->io, n->bar0 + off, val);
}

static UINT32 sq_doorbell(const ref_nvme_t *n, UINT16 qid) {
  return (UINT32)(n->bar0 + REF_NVME_DBELL_BASE +
                  (UINT64)(2u * qid) * n->doorbell_stride);
}

static UINT32 cq_doorbell(const ref_nvme_t *n, UINT16 qid) {
  return (UINT32)(n->bar0 + REF_NVME_DBELL_BASE +
                  (UINT64)(2u * qid + 1u) * n->doorbell_stride);
}

static UINT16 next_idx(UINT16 tail) {
  return (UINT16)((tail + 1u) % REF_NVME_QUEUE_SIZE);
}

static ref_status_t wait_completion(ref_nvme_t *n, BOOLEAN admin,
                                    UINT16 *cid_out) {
  UINT32 spins;
  for (spins = 0; spins < REF_NVME_WAIT_SPINS; ++spins) {
    ref_nvme_cqe_t *cq    = admin ? &n->q->admin_cq[n->ahead]
                                  : &n->q->io_cq[n->ihead];
    UINT16          phase = (UINT16)((cq->status >> 15) & 1u);
    if (phase == (admin ? n->admin_phase : n->io_phase)) {
      UINT16 status = (UINT16)(cq->status & 0x07FFu);
      if (admin) {
        n->ahead = next_idx(n->ahead);
        if (n->ahead == 0u)
          n->admin_phase ^= 1u;
        reg_set(n, cq_doorbell(n, 0u), n->ahead);
      } else {
        n->ihead = next_idx(n->ihead);
        if (n->ihead == 0u)
          n->io_phase ^= 1u;
        reg_set(n, cq_doorbell(n, REF_NVME_IO_QID), n->ihead);
      }
      if (cid_out)
        *cid_out = cq->cid;
      return status == 0u ? REF_OK : REF_ERR_IO;
    }
    ref_delay_us(&n->io, 1u);
  }
  return REF_ERR_TIMEOUT;
}

static ref_status_t submit_admin(ref_nvme_t *n, ref_nvme_sqe_t *sqe) {
  if (next_idx(n->atail) == n->ahead)
    return REF_ERR_BUSY;
  sqe->cid                 = n->atail;
  n->q->admin_sq[n->atail] = *sqe;
  n->atail                 = next_idx(n->atail);
  reg_set(n, sq_doorbell(n, 0u), n->atail);
  return wait_completion(n, TRUE, NULL);
}

static ref_status_t submit_io(ref_nvme_t *n, ref_nvme_sqe_t *sqe) {
  if (next_idx(n->itail) == n->ihead)
    return REF_ERR_BUSY;
  sqe->cid              = n->itail;
  n->q->io_sq[n->itail] = *sqe;
  n->itail              = next_idx(n->itail);
  reg_set(n, sq_doorbell(n, REF_NVME_IO_QID), n->itail);
  return wait_completion(n, FALSE, NULL);
}

ref_status_t ref_nvme_probe(ref_nvme_t *nvme, const ref_io_t *io, UINT64 bar0,
                            UINT32 nsid, ref_nvme_queues_t *queues) {
  UINT64         cap;
  UINT32         i, blocks = 0u, blksize;
  ref_nvme_sqe_t sqe = {0};
  ref_status_t   rc;

  if (!nvme || !io || !queues || nsid == 0u)
    return REF_ERR_INVAL;
  *nvme      = (ref_nvme_t){0};
  nvme->io   = *io;
  nvme->bar0 = bar0;
  nvme->nsid = nsid;
  nvme->q    = queues;

  cap = (UINT64)reg(nvme, REF_NVME_REG_CAP) |
        ((UINT64)reg(nvme, REF_NVME_REG_CAP + 4u) << 32);
  nvme->doorbell_stride = 4u << ((cap >> 32) & 0x0Fu);
  /* Disable then enable the controller and wait for CSTS.RDY. */
  reg_set(nvme, REF_NVME_REG_CC, 0u);
  for (i = 0; i < REF_NVME_WAIT_SPINS &&
              (reg(nvme, REF_NVME_REG_CSTS) & REF_NVME_CSTS_RDY) != 0u;
       ++i) {
    ref_delay_us(&nvme->io, 1u);
  }
  reg_set(nvme, REF_NVME_REG_AQA,
          (REF_NVME_QUEUE_SIZE - 1u) | ((REF_NVME_QUEUE_SIZE - 1u) << 16));
  reg_set(nvme, REF_NVME_REG_ASQ,
          (UINT32)((UINTN)queues->admin_sq & 0xFFFFFFFFu));
  reg_set(nvme, REF_NVME_REG_ASQ + 4u,
          (UINT32)((UINTN)queues->admin_sq >> 32));
  reg_set(nvme, REF_NVME_REG_ACQ,
          (UINT32)((UINTN)queues->admin_cq & 0xFFFFFFFFu));
  reg_set(nvme, REF_NVME_REG_ACQ + 4u,
          (UINT32)((UINTN)queues->admin_cq >> 32));
  reg_set(nvme, REF_NVME_REG_CC,
          REF_NVME_CC_EN | REF_NVME_CC_CSS | REF_NVME_CC_MPS);
  for (i = 0; i < REF_NVME_WAIT_SPINS &&
              (reg(nvme, REF_NVME_REG_CSTS) & REF_NVME_CSTS_RDY) == 0u;
       ++i) {
    ref_delay_us(&nvme->io, 1u);
  }
  if ((reg(nvme, REF_NVME_REG_CSTS) & REF_NVME_CSTS_RDY) == 0u) {
    return REF_ERR_TIMEOUT;
  }

  /* Create I/O completion queue, then I/O submission queue. */
  sqe.opcode = REF_NVME_OP_CREATE_CQ;
  sqe.prp1   = (UINT64)(UINTN)queues->io_cq;
  sqe.cdw10  = REF_NVME_IO_QID | ((REF_NVME_QUEUE_SIZE - 1u) << 16);
  sqe.cdw11  = 0x00000003u; /* physically contiguous + IRQ enabled */
  rc         = submit_admin(nvme, &sqe);
  if (rc != REF_OK)
    return rc;

  sqe        = (ref_nvme_sqe_t){0};
  sqe.opcode = REF_NVME_OP_CREATE_SQ;
  sqe.prp1   = (UINT64)(UINTN)queues->io_sq;
  sqe.cdw10  = REF_NVME_IO_QID | ((REF_NVME_QUEUE_SIZE - 1u) << 16);
  sqe.cdw11  = 0x00000003u | (REF_NVME_IO_QID << 16);
  rc         = submit_admin(nvme, &sqe);
  if (rc != REF_OK)
    return rc;

  /* Identify namespace: NSZE (bytes 0..7) and LBA format 0 size (bytes
   * 128..131, low 8 bits = bits per logical block). */
  sqe        = (ref_nvme_sqe_t){0};
  sqe.opcode = REF_NVME_OP_IDENTIFY;
  sqe.nsid   = nsid;
  sqe.prp1   = (UINT64)(UINTN)queues->identify;
  sqe.cdw10  = 0u;
  rc         = submit_admin(nvme, &sqe);
  if (rc != REF_OK)
    return rc;

  {
    const UINT8 *id   = queues->identify;
    UINT64       nsze = 0;
    for (i = 0; i < 8u; ++i)
      nsze |= (UINT64)id[i] << (8u * i);
    blksize = 1u << (id[128u] & 0x3Fu);
    blocks  = (UINT32)nsze;
  }
  nvme->block_size         = blksize;
  nvme->blkdev.name[0]     = 'n';
  nvme->blkdev.name[1]     = 'v';
  nvme->blkdev.name[2]     = 'm';
  nvme->blkdev.name[3]     = 'e';
  nvme->blkdev.name[4]     = (char)('0' + (nsid % 10u));
  nvme->blkdev.sector_size = blksize;
  nvme->blkdev.read        = ref_nvme_read;
  nvme->blkdev.write       = ref_nvme_write;
  nvme->blkdev.priv        = nvme;
  nvme->blkdev.sectors     = (UINT64)blocks;
  nvme->present            = TRUE;
  return REF_OK;
}

static ref_status_t nvme_transfer(ref_nvme_t *n, UINT64 lba, UINT32 count,
                                  UINT8 *buf, BOOLEAN write) {
  ref_nvme_sqe_t sqe   = {0};
  UINT32         bytes = count * n->block_size;
  UINT64         addr  = (UINT64)(UINTN)buf;

  sqe.opcode = write ? REF_NVME_OP_WRITE : REF_NVME_OP_READ;
  sqe.nsid   = n->nsid;
  sqe.cdw10  = (UINT32)(lba & 0xFFFFFFFFu);
  sqe.cdw11  = (UINT32)(lba >> 32);
  sqe.cdw12  = count - 1u;
  sqe.prp1   = addr;
  if (bytes <= 4096u) {
    sqe.prp2 = 0u;
  } else {
    UINT32 i, pages = (bytes + 4095u) / 4096u;
    if (pages > REF_NVME_PRPT_ENTRIES)
      return REF_ERR_INVAL;
    for (i = 0; i < pages; ++i) {
      n->q->prp_list[i] = addr + (UINT64)i * 4096u;
    }
    sqe.prp2 = (UINT64)(UINTN)n->q->prp_list;
  }
  return submit_io(n, &sqe);
}

ref_status_t ref_nvme_read(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                           UINT8 *buf) {
  ref_nvme_t  *n;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  n = (ref_nvme_t *)dev->priv;
  if (!n || !n->present)
    return REF_ERR_NODEV;
  if (count > REF_NVME_MAX_XFER_BLOCKS)
    return REF_ERR_INVAL;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return nvme_transfer(n, lba, count, buf, FALSE);
}

ref_status_t ref_nvme_write(ref_blkdev_t *dev, UINT64 lba, UINT32 count,
                            const UINT8 *buf) {
  ref_nvme_t  *n;
  ref_status_t rc;
  if (!dev)
    return REF_ERR_INVAL;
  n = (ref_nvme_t *)dev->priv;
  if (!n || !n->present || dev->read_only)
    return REF_ERR_NODEV;
  if (count > REF_NVME_MAX_XFER_BLOCKS)
    return REF_ERR_INVAL;
  rc = ref_blk_check(dev, lba, count, buf);
  if (rc != REF_OK)
    return rc;
  return nvme_transfer(n, lba, count, (UINT8 *)buf, TRUE);
}
