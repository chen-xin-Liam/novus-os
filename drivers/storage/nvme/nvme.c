#include "nvme.h"
#include "../smart.h"
#include "novus/block.h"
#include "kernel.h"
#include "mm.h"
#include "pci.h"
#include "pmm.h"
#include <stddef.h>

#define NVME_MAX_CONTROLLERS 4u
#define NVME_QUEUE_DEPTH 4u
#define NVME_TIMEOUT 10000000u
#define NVME_CSTS 0x1Cu
#define NVME_AQA 0x24u
#define NVME_ASQ 0x28u
#define NVME_ACQ 0x30u
#define NVME_CC 0x14u
#define NVME_CAP 0x00u
#define NVME_DOORBELL 0x1000u
#define NVME_CSTS_RDY 0x01u
#define NVME_CSTS_CFS 0x02u
#define NVME_CC_EN 0x01u
#define NVME_CC_IOSQES (6u << 16)
#define NVME_CC_IOCQES (4u << 20)
#define NVME_ADMIN_CREATE_SQ 0x01u
#define NVME_ADMIN_CREATE_CQ 0x05u
#define NVME_ADMIN_IDENTIFY 0x06u
#define NVME_ADMIN_GET_LOG 0x02u
#define NVME_LOG_SMART 0x02u
#define NVME_NVM_WRITE 0x01u
#define NVME_NVM_READ 0x02u
#define NVME_NVM_FLUSH 0x00u
#define NVME_DATA_BYTES 4096u
#define NVME_CNS_NAMESPACE 0x00u
#define NVME_CNS_CONTROLLER 0x01u
#define NVME_CNS_ACTIVE_NS 0x02u

typedef struct __attribute__((packed)) {
  UINT8 opcode;
  UINT8 flags;
  UINT16 cid;
  UINT32 nsid;
  UINT64 reserved;
  UINT64 mptr;
  UINT64 prp1;
  UINT64 prp2;
  UINT32 cdw10;
  UINT32 cdw11;
  UINT32 cdw12;
  UINT32 cdw13;
  UINT32 cdw14;
  UINT32 cdw15;
} nvme_cmd_t;

typedef struct __attribute__((packed)) {
  UINT32 result;
  UINT32 reserved;
  UINT16 sq_head;
  UINT16 sq_id;
  UINT16 cid;
  UINT16 status;
} nvme_cpl_t;

typedef struct {
  UINT64 sq_phys;
  UINT64 cq_phys;
  nvme_cmd_t *sq;
  volatile nvme_cpl_t *cq;
  volatile UINT32 *sq_db;
  volatile UINT32 *cq_db;
  UINT16 sq_tail;
  UINT16 cq_head;
  UINT16 depth;
  UINT8 phase;
} nvme_queue_t;

typedef struct {
  volatile UINT8 *regs;
  UINT64 cap;
  UINT64 data_phys;
  UINT8 *data;
  UINT32 nsid;
  UINT32 block_size;
  UINT32 sectors_per_block;
  UINT64 block_count;
  UINT16 next_cid;
  volatile int locked;
  int enabled;
  nvme_queue_t admin;
  nvme_queue_t io;
  blkdev_t dev;
  char name[8];
  char model[24];
  char serial[16];
} nvme_ctrl_t;

/* A namespace is what the block layer mounts; one controller can own several.
 * The shared controller carries the queues and registers, while each entry
 * below records its own nsid, geometry and blkdev_t. */
typedef struct {
  nvme_ctrl_t *ctrl;
  UINT32 nsid;
  UINT32 block_size;
  UINT32 sectors_per_block;
  UINT64 block_count;
  blkdev_t dev;
  char name[8];
} nvme_ns_t;

#define NVME_MAX_NS 16u

static nvme_ctrl_t nvme_controllers[NVME_MAX_CONTROLLERS];
static nvme_ns_t nvme_ns[NVME_MAX_NS];
static UINTN nvme_controller_count;
static UINTN nvme_ns_count;

static UINT32 nvme_read32(volatile UINT8 *regs, UINT32 offset) {
  return *(volatile UINT32 *)(regs + offset);
}

static void nvme_write32(volatile UINT8 *regs, UINT32 offset, UINT32 value) {
  *(volatile UINT32 *)(regs + offset) = value;
}

static UINT64 nvme_read64(volatile UINT8 *regs, UINT32 offset) {
  return *(volatile UINT64 *)(regs + offset);
}

static void nvme_write64(volatile UINT8 *regs, UINT32 offset, UINT64 value) {
  *(volatile UINT64 *)(regs + offset) = value;
}

static int nvme_wait_ready(nvme_ctrl_t *ctrl, int ready) {
  UINT32 i;
  for (i = 0; i < NVME_TIMEOUT; i++) {
    UINT32 status = nvme_read32(ctrl->regs, NVME_CSTS);
    if ((status & NVME_CSTS_CFS) != 0u) {
      return -1;
    }
    if (((status & NVME_CSTS_RDY) != 0u) == ready) {
      return 0;
    }
  }
  return -1;
}

static int nvme_dma_ok(UINT64 phys) {
  return phys != 0 && phys < 0x100000000ULL &&
         phys <= 0x100000000ULL - 4096u;
}

static UINT64 nvme_alloc_page(void) {
  UINT64 phys = (UINT64)(UINTN)pmm_alloc_contig(1);
  if (!nvme_dma_ok(phys)) {
    if (phys != 0) {
      pmm_free_page((void *)(UINTN)phys);
    }
    return 0;
  }
  memset(phys_to_virt(phys), 0, 4096);
  return phys;
}

static void nvme_free_ctrl(nvme_ctrl_t *ctrl) {
  if (ctrl->enabled) {
    UINT32 cc = nvme_read32(ctrl->regs, NVME_CC);
    nvme_write32(ctrl->regs, NVME_CC, cc & ~NVME_CC_EN);
    if (nvme_wait_ready(ctrl, 0) != 0) {
      return;
    }
    ctrl->enabled = 0;
  }
  if (ctrl->data_phys != 0) {
    pmm_free_page((void *)(UINTN)ctrl->data_phys);
  }
  if (ctrl->io.cq_phys != 0) {
    pmm_free_page((void *)(UINTN)ctrl->io.cq_phys);
  }
  if (ctrl->io.sq_phys != 0) {
    pmm_free_page((void *)(UINTN)ctrl->io.sq_phys);
  }
  if (ctrl->admin.cq_phys != 0) {
    pmm_free_page((void *)(UINTN)ctrl->admin.cq_phys);
  }
  if (ctrl->admin.sq_phys != 0) {
    pmm_free_page((void *)(UINTN)ctrl->admin.sq_phys);
  }
  memset(ctrl, 0, sizeof(*ctrl));
}

static UINT64 nvme_bar0(const pci_dev_t *dev) {
  /* BAR0 must describe memory-mapped registers, not I/O space. This
   * implementation accesses the BAR through the direct map and therefore
   * rejects bases outside the address range it can map here. */
  UINT32 low = pci_read32(dev->bus, dev->dev, dev->func, 0x10u);
  UINT32 type = low & 0x6u;
  UINT64 base;

  if ((low & 1u) != 0u || type == 0x6u) {
    return 0;
  }
  base = (UINT64)(low & 0xFFFFFFF0u);
  if (type == 0x4u) {
    UINT32 high = pci_read32(dev->bus, dev->dev, dev->func, 0x14u);
    base |= (UINT64)high << 32;
  } else if (type != 0u) {
    return 0;
  }
  if (base == 0) {
    return 0;
  }
  /* The controller's registers always get an uncacheable mapping, wherever
   * the firmware put the BAR: through the identity map a cached copy of
   * CAP/CC would answer with stale data, and on a machine whose BAR sits
   * above 4 GiB the identity map does not cover it at all. mm_map_phys()
   * rounds the base down to a 2 MiB boundary and returns that page, so the
   * offset inside the page has to be added back - without it the CAP read
   * lands megabytes away and the probe gives up with "unsupported queue
   * depth". */
  {
    void *m = mm_map_phys(base, 0x100000, MM_MAP_UC);

    if (m == NULL) {
      return 0;
    }
    return (UINT64)(UINTN)m + (base & 0x1FFFFFULL);
  }
}

static int nvme_queue_init(nvme_ctrl_t *ctrl, nvme_queue_t *queue,
                           UINT16 qid, UINT16 depth) {
  UINT32 shift = 2u + (UINT32)((ctrl->cap >> 32) & 0xFu);
  UINT32 sq_offset = NVME_DOORBELL +
                     ((UINT32)(qid * 2u) << shift);
  UINT32 cq_offset = NVME_DOORBELL +
                     ((UINT32)(qid * 2u + 1u) << shift);

  if (sq_offset >= 0x10000u || cq_offset >= 0x10000u) {
    return -1;
  }
  queue->sq_phys = nvme_alloc_page();
  queue->cq_phys = nvme_alloc_page();
  if (queue->sq_phys == 0 || queue->cq_phys == 0) {
    return -1;
  }
  queue->sq = (nvme_cmd_t *)phys_to_virt(queue->sq_phys);
  queue->cq = (volatile nvme_cpl_t *)phys_to_virt(queue->cq_phys);
  queue->sq_db = (volatile UINT32 *)(ctrl->regs + sq_offset);
  queue->cq_db = (volatile UINT32 *)(ctrl->regs + cq_offset);
  queue->depth = depth;
  queue->sq_tail = 0;
  queue->cq_head = 0;
  queue->phase = 1;
  memset(queue->sq, 0, 4096);
  memset((void *)queue->cq, 0, 4096);
  return 0;
}

static UINT32 nvme_cmd_errors;

static int nvme_submit(nvme_queue_t *queue, const nvme_cmd_t *command) {
  nvme_cpl_t completion;
  UINT32 i;
  int rc;

  /* A queue nobody set up has no pages behind it: sq/cq and both doorbells are
   * NULL and depth is 0. Writing the command into sq[tail] then stores 64
   * bytes through a NULL pointer, which takes the whole machine to the blue
   * screen during a mount probe (observed on QEMU with an NVMe namespace
   * attached: #PF, write, cr2=0, movups %xmm0,(%rax) at the sq store). A block
   * device whose queue is missing should report an I/O error so the caller can
   * skip it, not fault. */
  if (queue == NULL || command == NULL || queue->sq == NULL ||
      queue->cq == NULL || queue->sq_db == NULL || queue->cq_db == NULL ||
      queue->depth == 0u) {
    return -1;
  }

  /* A command becomes visible before the SQ tail doorbell notifies the
   * controller. Completion phase distinguishes a fresh CQ entry from
   * entries left from the previous wrap of this fixed-depth queue. */
  queue->sq[queue->sq_tail] = *command;
  __sync_synchronize();
  queue->sq_tail = (UINT16)((queue->sq_tail + 1u) % queue->depth);
  *queue->sq_db = queue->sq_tail;
  for (i = 0; i < NVME_TIMEOUT; i++) {
    completion = queue->cq[queue->cq_head];
    if ((completion.status & 1u) == queue->phase) {
      /* The completion is consumed before its status is judged. A failing
       * command used to return with cq_head still on that entry, and its phase
       * bit keeps matching until the head moves: every later submit read the
       * same entry back, reported the same error and never wrote a doorbell,
       * so one refused command (a write to a write-protected namespace, an LBA
       * the drive rejected) turned the controller into a device that answered
       * nothing until the next boot - reads included. */
      rc = ((completion.status >> 1) != 0u) ? -1 : 0;
      if (rc != 0 && nvme_cmd_errors < 8u) {
        /* First few failures only, so a bad namespace does not bury the log. */
        nvme_cmd_errors++;
        kputs("[NVME] cmd ");
        kputs_hex((UINT64)command->opcode);
        kputs(" failed status ");
        kputs_hex((UINT64)(completion.status >> 1));
        kputs("\n");
      }
      queue->cq_head++;
      if (queue->cq_head == queue->depth) {
        queue->cq_head = 0;
        queue->phase ^= 1u;
      }
      __sync_synchronize();
      *queue->cq_db = queue->cq_head;
      return rc;
    }
  }
  return -1;
}

static int nvme_admin(nvme_ctrl_t *ctrl, nvme_cmd_t *command) {
  command->cid = ctrl->next_cid++;
  return nvme_submit(&ctrl->admin, command);
}

static int nvme_identify(nvme_ctrl_t *ctrl, UINT32 nsid, UINT32 cns) {
  nvme_cmd_t command;
  memset(&command, 0, sizeof(command));
  memset(ctrl->data, 0, 4096);
  command.opcode = NVME_ADMIN_IDENTIFY;
  command.nsid = nsid;
  command.prp1 = ctrl->data_phys;
  command.cdw10 = cns;
  return nvme_admin(ctrl, &command);
}

static int nvme_create_io_queues(nvme_ctrl_t *ctrl) {
  nvme_cmd_t command;

  /* The I/O completion queue is created before its submission queue,
   * allowing the latter's create command to name an already-existing CQ.
   * Both queues use the allocated page bases supplied in PRP1. */
  if (nvme_queue_init(ctrl, &ctrl->io, 1u, NVME_QUEUE_DEPTH) != 0) {
    return -1;
  }
  memset(&command, 0, sizeof(command));
  command.opcode = NVME_ADMIN_CREATE_CQ;
  command.prp1 = ctrl->io.cq_phys;
  command.cdw10 = ((NVME_QUEUE_DEPTH - 1u) << 16) | 1u;
  command.cdw11 = 1u;
  if (nvme_admin(ctrl, &command) != 0) {
    return -1;
  }
  memset(&command, 0, sizeof(command));
  command.opcode = NVME_ADMIN_CREATE_SQ;
  command.prp1 = ctrl->io.sq_phys;
  command.cdw10 = ((NVME_QUEUE_DEPTH - 1u) << 16) | 1u;
  command.cdw11 = (1u << 16) | 1u;
  return nvme_admin(ctrl, &command);
}

/* Identify every active namespace on the controller and register each as its
 * own block device. Returns the number of namespaces registered (0 on none). */
static int nvme_xfer(nvme_ns_t *ns, UINT64 sector, UINTN count, void *buffer,
                     int write);
static int nvme_blk_read(void *ctx, UINT64 sector, UINTN count, void *buf);
static int nvme_blk_write(void *ctx, UINT64 sector, UINTN count,
                         const void *buf);
static int nvme_blk_flush(void *ctx);
static int nvme_blk_smart(void *ctx, blk_smart_t *out);

static int nvme_setup_namespaces(nvme_ctrl_t *ctrl) {
  UINT32 nslist[64];
  UINT32 idx;
  int registered = 0;

  if (nvme_identify(ctrl, 0, NVME_CNS_ACTIVE_NS) != 0) {
    return 0;
  }
  for (idx = 0; idx < 64; idx++) {
    UINT32 v = 0;
    memcpy(&v, ctrl->data + idx * 4u, sizeof(v));
    nslist[idx] = v;
    if (v == 0u) {
      break;
    }
  }
  for (idx = 0; idx < 64; idx++) {
    UINT32 nsid = nslist[idx];
    UINT64 blocks;
    UINT32 format;
    UINT32 metadata;
    UINT32 data_shift;
    UINT32 logical_bytes;
    nvme_ns_t *ns;

    if (nsid == 0u) {
      break;
    }
    if (nvme_ns_count >= NVME_MAX_NS) {
      break;
    }
    if (nvme_identify(ctrl, nsid, NVME_CNS_NAMESPACE) != 0) {
      continue;
    }
    memcpy(&blocks, ctrl->data, sizeof(blocks));
    format = ctrl->data[26] & 0x0Fu;
    if (format >= 16u) {
      continue;
    }
    metadata = (UINT32)ctrl->data[128u + format * 4u] |
               ((UINT32)ctrl->data[129u + format * 4u] << 8);
    data_shift = ctrl->data[130u + format * 4u];
    if (metadata != 0u || data_shift >= 32u) {
      continue;
    }
    logical_bytes = 1u << data_shift;
    if (logical_bytes < BLKDEV_SECTOR_SIZE ||
        logical_bytes > BLKDEV_BLOCK_MAX ||
        logical_bytes % BLKDEV_SECTOR_SIZE != 0u || blocks == 0u) {
      continue;
    }
    if (blocks > (~(UINT64)0) / (logical_bytes / BLKDEV_SECTOR_SIZE)) {
      continue;
    }
    ns = &nvme_ns[nvme_ns_count];
    memset(ns, 0, sizeof(*ns));
    ns->ctrl = ctrl;
    ns->nsid = nsid;
    ns->block_size = logical_bytes;
    ns->sectors_per_block = logical_bytes / BLKDEV_SECTOR_SIZE;
    ns->block_count = blocks;
    ns->dev.name = ns->name;
    ns->dev.sector_count = blocks * ns->sectors_per_block;
    ns->dev.block_size = logical_bytes;
    ns->dev.flags = 0;
    ns->dev.ctx = ns;
    ns->dev.read = nvme_blk_read;
    ns->dev.write = nvme_blk_write;
    ns->dev.flush = nvme_blk_flush;
    ns->dev.smart = nvme_blk_smart;
    /* The first namespace keeps the classic "nvmeN"; extras follow the
     * "nvmeNnM" convention. */
    if (registered == 0) {
      ns->name[0] = 'n'; ns->name[1] = 'v'; ns->name[2] = 'm';
      ns->name[3] = 'e'; ns->name[4] = (char)('0' + nvme_controller_count);
      ns->name[5] = '\0';
    } else {
      UINT32 sub = (UINT32)registered + 1u;
      ns->name[0] = 'n'; ns->name[1] = 'v'; ns->name[2] = 'm';
      ns->name[3] = 'e'; ns->name[4] = (char)('0' + nvme_controller_count);
      ns->name[5] = 'n';
      ns->name[6] = (char)('0' + (sub % 10u));
      ns->name[7] = '\0';
    }
    if (blkdev_register(&ns->dev) == 0) {
      nvme_ns_count++;
      registered++;
      if (nvme_xfer(ns, 0, 1, ctrl->data, 0) == 0) {
        kputs("[NVMe] LBA 0 read PASS\n");
      } else {
        kputs("[NVMe] LBA 0 read FAIL\n");
      }
      kputs("[NVMe] namespace ");
      kputs(ns->name);
      kputs(" blocks ");
      kputs_hex(blocks);
      kputs(" logical block bytes ");
      kputs_hex(logical_bytes);
      kputs("\n");
    }
  }
  return registered;
}

/* One NVM command moving nlb contiguous logical blocks from lba. The data
 * rides in the single PRP entry that covers the 4 KiB staging page, so the
 * caller has to fit nlb * block_size inside it (nvme_xfer does). */
static int nvme_io_blocks(nvme_ns_t *ns, UINT64 lba, UINT32 nlb, int write) {
  nvme_ctrl_t *ctrl = ns->ctrl;
  nvme_cmd_t command;
  memset(&command, 0, sizeof(command));
  command.opcode = write ? NVME_NVM_WRITE : NVME_NVM_READ;
  command.nsid = ns->nsid;
  command.prp1 = ctrl->data_phys;
  command.cdw10 = (UINT32)lba;
  command.cdw11 = (UINT32)(lba >> 32);
  /* NLB is zero-based, so a count of 1 encodes as 0. Leaving it at 0 for
   * every transfer made the controller move one block per command: a 64 KiB
   * read of 512-byte blocks cost 128 round trips instead of 16. */
  command.cdw12 = nlb - 1u;
  command.cid = ctrl->next_cid++;
  return nvme_submit(&ctrl->io, &command);
}

static int nvme_lock(nvme_ctrl_t *ctrl) {
  UINT32 i;
  for (i = 0; i < NVME_TIMEOUT; i++) {
    if (__sync_lock_test_and_set(&ctrl->locked, 1) == 0) {
      return 0;
    }
  }
  return -1;
}

static int nvme_xfer(nvme_ns_t *ns, UINT64 sector, UINTN count,
                     void *buffer, int write) {
  nvme_ctrl_t *ctrl = ns->ctrl;
  UINT8 *user;
  UINT32 spb;
  UINT32 block_bytes;

  if (ns == NULL || ctrl == NULL || buffer == NULL) {
    return -1;
  }
  user = (UINT8 *)buffer;
  spb = ns->sectors_per_block;
  block_bytes = ns->block_size;
  if (count == 0 || spb == 0 || nvme_lock(ctrl) != 0) {
    return -1;
  }
  while (count != 0) {
    UINT64 lba = sector / spb;
    UINT32 within = (UINT32)(sector % spb);
    UINTN chunk;

    if (within != 0 || count < spb) {
      /* Partial block: fetch it, patch the touched sectors, write it back.
       * Correct for a stray sector, but it cannot be batched. */
      if (nvme_io_blocks(ns, lba, 1u, 0) != 0) {
        __sync_lock_release(&ctrl->locked);
        return -1;
      }
      chunk = spb - within;
      if (chunk > count) {
        chunk = count;
      }
      if (write) {
        memcpy(ctrl->data + within * BLKDEV_SECTOR_SIZE, user,
               chunk * BLKDEV_SECTOR_SIZE);
        if (nvme_io_blocks(ns, lba, 1u, 1) != 0) {
          __sync_lock_release(&ctrl->locked);
          return -1;
        }
      } else {
        memcpy(user, ctrl->data + within * BLKDEV_SECTOR_SIZE,
               chunk * BLKDEV_SECTOR_SIZE);
      }
    } else {
      /* Whole blocks: move as many as the staging page holds per command,
       * so a large read costs one round trip per page rather than per block. */
      UINT32 max_blocks = NVME_DATA_BYTES / block_bytes;
      UINT32 blocks = (UINT32)(count / spb);
      UINTN bytes;

      if (blocks > max_blocks) {
        blocks = max_blocks;
      }
      bytes = (UINTN)blocks * block_bytes;
      if (write) {
        memcpy(ctrl->data, user, bytes);
      }
      if (nvme_io_blocks(ns, lba, blocks, write) != 0) {
        __sync_lock_release(&ctrl->locked);
        return -1;
      }
      if (!write) {
        memcpy(user, ctrl->data, bytes);
      }
      chunk = (UINTN)blocks * spb;
    }
    sector += chunk;
    count -= chunk;
    user += chunk * BLKDEV_SECTOR_SIZE;
  }
  __sync_lock_release(&ctrl->locked);
  return 0;
}

static int nvme_blk_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  return nvme_xfer((nvme_ns_t *)ctx, sector, count, buf, 0);
}

static int nvme_blk_write(void *ctx, UINT64 sector, UINTN count,
                          const void *buf) {
  return nvme_xfer((nvme_ns_t *)ctx, sector, count, (void *)buf, 1);
}

static int nvme_blk_flush(void *ctx) {
  nvme_ns_t *ns = (nvme_ns_t *)ctx;
  nvme_ctrl_t *ctrl;
  nvme_cmd_t command;
  int rc;

  if (ns == NULL || ns->ctrl == NULL) {
    return -1;
  }
  ctrl = ns->ctrl;
  if (nvme_lock(ctrl) != 0) {
    return -1;
  }
  /* Flush (opcode 0x00) carries no data: PRPs stay zero and the namespace
   * id alone selects what the controller should drain. */
  memset(&command, 0, sizeof(command));
  command.opcode = NVME_NVM_FLUSH;
  command.nsid = ns->nsid;
  command.cid = ctrl->next_cid++;
  rc = nvme_submit(&ctrl->io, &command);
  __sync_lock_release(&ctrl->locked);
  return rc;
}

/* Get Log Page (LID 0x02, SMART/Health Information): one 512-byte page in
 * ctrl->data. NUMDL = 127 (128 dwords minus one), LID in bits 31:16 of
 * CDW10; NSID 0xFFFFFFFF selects the controller-wide log. */
static int nvme_get_smart_log(nvme_ctrl_t *ctrl) {
  nvme_cmd_t command;

  memset(ctrl->data, 0, SMART_NVME_LOG_BYTES);
  memset(&command, 0, sizeof(command));
  command.opcode = NVME_ADMIN_GET_LOG;
  command.nsid = 0xFFFFFFFFu;
  command.prp1 = ctrl->data_phys;
  command.cdw10 = ((UINT32)NVME_LOG_SMART << 16) | 127u;
  return nvme_admin(ctrl, &command);
}

static int nvme_blk_smart(void *ctx, blk_smart_t *out) {
  nvme_ns_t *ns = (nvme_ns_t *)ctx;
  nvme_ctrl_t *ctrl;
  UINT32 i;
  int rc;

  if (ns == NULL || ns->ctrl == NULL || out == NULL) {
    return BLK_SMART_RC_ERROR;
  }
  ctrl = ns->ctrl;
  smart_reset(out);
  out->kind = BLK_SMART_KIND_NVME;
  for (i = 0; i + 1u < (UINT32)sizeof(out->model) &&
                  ctrl->model[i] != '\0'; i++) {
    out->model[i] = ctrl->model[i];
  }
  for (i = 0; i + 1u < (UINT32)sizeof(out->serial) &&
                  ctrl->serial[i] != '\0'; i++) {
    out->serial[i] = ctrl->serial[i];
  }
  if (nvme_lock(ctrl) != 0) {
    return BLK_SMART_RC_ERROR;
  }
  rc = nvme_get_smart_log(ctrl);
  if (rc == 0) {
    smart_parse_nvme_log(ctrl->data, out);
  }
  __sync_lock_release(&ctrl->locked);
  return (rc == 0) ? BLK_SMART_RC_OK : BLK_SMART_RC_ERROR;
}

static int nvme_controller_init(const pci_dev_t *pci) {
  nvme_ctrl_t *ctrl;
  UINT64 bar;
  UINT32 cc;
  UINT32 doorbell_shift;

  if (nvme_controller_count >= NVME_MAX_CONTROLLERS) {
    return -1;
  }
  bar = nvme_bar0(pci);
  if (bar == 0) {
    kputs("[NVMe] BAR0 not mapped below 4 GiB\n");
    return -1;
  }
  ctrl = &nvme_controllers[nvme_controller_count];
  memset(ctrl, 0, sizeof(*ctrl));
  ctrl->regs = (volatile UINT8 *)(UINTN)bar;
  /* Decoding first, CAP second. While Memory Space Enable is clear every
   * register reads back 0xFFFFFFFF, and that value has a nonsense MPSMIN
   * field, so the report came out as "unsupported page size" when the real
   * problem was that nothing was decoded at all. QEMU's firmware leaves the
   * bit set by luck; a laptop's firmware need not. */
  pci_enable_device(pci);
  ctrl->cap = nvme_read64(ctrl->regs, NVME_CAP);
  if ((ctrl->cap & 0xFFFFu) < NVME_QUEUE_DEPTH - 1u ||
      ((ctrl->cap >> 48) & 0xFu) != 0u ||
      (((ctrl->cap >> 37) & 1u) == 0u)) {
    /* Which of the three fields actually failed, and what came back: the
     * single message above was true about all three possibilities but told
     * us nothing about which one it was. */
    {
      static const char hx[] = "0123456789abcdef";
      /* The seven fields below are 137 characters together; 96 was a stack
       * overflow that only fired on the failure path (a machine that boots
       * from USB still probes NVMe first and normally fails here). */
      char msg[192];
      int n = 0, i;
      const char *pre = "[NVMe] cap=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      for (i = 15; i >= 0; i--) msg[n++] = hx[(ctrl->cap >> (i * 4)) & 0xFu];
      pre = " bar=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      for (i = 15; i >= 0; i--) msg[n++] = hx[(bar >> (i * 4)) & 0xFu];
      pre = " cfg10=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      { UINT32 v = pci_read32(pci->bus, pci->dev, pci->func, 0x10u);
        for (i = 7; i >= 0; i--) msg[n++] = hx[(v >> (i * 4)) & 0xFu]; }
      pre = " cfg14=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      { UINT32 v = pci_read32(pci->bus, pci->dev, pci->func, 0x14u);
        for (i = 7; i >= 0; i--) msg[n++] = hx[(v >> (i * 4)) & 0xFu]; }
      pre = " cfg00=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      { UINT32 v = pci_read32(pci->bus, pci->dev, pci->func, 0x00u);
        for (i = 7; i >= 0; i--) msg[n++] = hx[(v >> (i * 4)) & 0xFu]; }
      pre = " cfg08=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      { UINT32 v = pci_read32(pci->bus, pci->dev, pci->func, 0x08u);
        for (i = 7; i >= 0; i--) msg[n++] = hx[(v >> (i * 4)) & 0xFu]; }
      pre = " cmd=0x";
      for (i = 0; pre[i]; i++) msg[n++] = pre[i];
      { UINT32 v = pci_read32(pci->bus, pci->dev, pci->func, 0x04u);
        for (i = 3; i >= 0; i--) msg[n++] = hx[(v >> (i * 4)) & 0xFu]; }
      msg[n++] = '\n';
      msg[n] = '\0';
      kputs(msg);
    }
    return -1;
  }
  doorbell_shift = 2u + (UINT32)((ctrl->cap >> 32) & 0xFu);
  if (doorbell_shift > 10u) {
    kputs("[NVMe] unsupported doorbell stride\n");
    return -1;
  }
  cc = nvme_read32(ctrl->regs, NVME_CC);
  if ((cc & NVME_CC_EN) != 0u) {
    nvme_write32(ctrl->regs, NVME_CC, cc & ~NVME_CC_EN);
    if (nvme_wait_ready(ctrl, 0) != 0) {
      kputs("[NVMe] controller disable timed out\n");
      return -1;
    }
  }
  ctrl->admin.sq_phys = nvme_alloc_page();
  ctrl->admin.cq_phys = nvme_alloc_page();
  ctrl->data_phys = nvme_alloc_page();
  if (ctrl->admin.sq_phys == 0 || ctrl->admin.cq_phys == 0 ||
      ctrl->data_phys == 0) {
    nvme_free_ctrl(ctrl);
    return -1;
  }
  ctrl->admin.sq = (nvme_cmd_t *)phys_to_virt(ctrl->admin.sq_phys);
  ctrl->admin.cq = (volatile nvme_cpl_t *)phys_to_virt(ctrl->admin.cq_phys);
  ctrl->admin.sq_db = (volatile UINT32 *)(ctrl->regs + NVME_DOORBELL);
  ctrl->admin.cq_db = (volatile UINT32 *)(ctrl->regs + NVME_DOORBELL +
                       (1u << doorbell_shift));
  ctrl->admin.depth = NVME_QUEUE_DEPTH;
  ctrl->admin.phase = 1;
  ctrl->data = (UINT8 *)phys_to_virt(ctrl->data_phys);
  /* ASQ, ACQ, and AQA are set up while the controller is disabled; EN is
   * then written once they describe valid, zeroed DMA queue storage.
   * This prevents the controller from fetching incomplete queue entries. */
  memset(ctrl->admin.sq, 0, 4096);
  memset((void *)ctrl->admin.cq, 0, 4096);
  nvme_write32(ctrl->regs, NVME_AQA,
               ((NVME_QUEUE_DEPTH - 1u) << 16) | (NVME_QUEUE_DEPTH - 1u));
  nvme_write64(ctrl->regs, NVME_ASQ, ctrl->admin.sq_phys);
  nvme_write64(ctrl->regs, NVME_ACQ, ctrl->admin.cq_phys);
  ctrl->enabled = 1;
  nvme_write32(ctrl->regs, NVME_CC,
               NVME_CC_EN | NVME_CC_IOSQES | NVME_CC_IOCQES);
  if (nvme_wait_ready(ctrl, 1) != 0) {
    kputs("[NVMe] controller enable timed out\n");
    nvme_free_ctrl(ctrl);
    return -1;
  }
  if (nvme_identify(ctrl, 0, NVME_CNS_CONTROLLER) != 0) {
    kputs("[NVMe] admin identify failed\n");
    nvme_free_ctrl(ctrl);
    return -1;
  }
  smart_parse_nvme_identify(ctrl->data, ctrl->model,
                            (UINT32)sizeof(ctrl->model), ctrl->serial,
                            (UINT32)sizeof(ctrl->serial));
  if (nvme_create_io_queues(ctrl) != 0) {
    kputs("[NVMe] I/O queue setup failed\n");
    nvme_free_ctrl(ctrl);
    return -1;
  }
  if (nvme_setup_namespaces(ctrl) <= 0) {
    kputs("[NVMe] no usable namespace found\n");
    nvme_free_ctrl(ctrl);
    return -1;
  }
  nvme_controller_count++;
  return 0;
}

int nvme_init(void) {
  pci_dev_t devices[PCI_MAX_DEVICES];
  int count = pci_scan(devices, PCI_MAX_DEVICES);
  int found = 0;
  int i;

  if (count < 0) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    if (devices[i].class_code == 0x01u && devices[i].subclass == 0x08u &&
        nvme_controller_init(&devices[i]) == 0) {
      found++;
    }
  }
  return found;
}
