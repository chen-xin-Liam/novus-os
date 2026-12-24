/**
 * Novus OS - NVMe submission/completion queue regression (host build).
 *
 * The driver talks to a controller through nothing but memory: the SQ and CQ
 * are ordinary pages, the doorbells are two MMIO words. That is enough to
 * drive nvme_submit() from a host test with a scripted completion queue, which
 * is the only way to hit the failing-command path without a drive that really
 * refuses an LBA.
 *
 * The bug this pins down: a completion carrying an error used to be read and
 * left in place. Its phase bit keeps matching cq_head until the head moves, so
 * the next submit read the same stale entry, failed again, and never wrote a
 * doorbell - the controller stopped answering anything, reads included, until
 * the next boot. One refused write was enough.
 */
#include <stdio.h>
#include <stdlib.h>

#include "../drivers/storage/nvme/nvme.c"

/* The probe path (nvme_init) is not what this suite drives, but it lives in the
 * same translation unit and links against the PCI/MM layers. Keep it out of the
 * way with stubs rather than pulling those layers in. */
void *pmm_alloc_contig(UINT32 count) { (void)count; return NULL; }
int pci_scan(pci_dev_t *out, int max) { (void)out; (void)max; return 0; }
UINT32 pci_read32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off) {
  (void)bus; (void)dev; (void)func; (void)off;
  return 0xFFFFFFFFu;
}
void pci_enable_device(const pci_dev_t *d) { (void)d; }
void *mm_map_phys(UINT64 phys, UINT64 size, UINT32 flags) {
  (void)phys; (void)size; (void)flags;
  return NULL;
}
int blkdev_register(blkdev_t *dev) { (void)dev; return -1; }

static UINT32 checks;

#define CHECK(condition) do { \
  checks++; \
  if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
    exit(1); \
  } \
} while (0)

/* A completion the controller would post: status field in bits 15:1, phase tag
 * in bit 0. `err` is the status field (0 = success), `phase` the tag. */
static UINT16 cpl(UINT16 err, UINT8 phase) {
  return (UINT16)((UINT16)(err << 1) | (UINT16)(phase & 1u));
}

#define QDEPTH 4u

typedef struct {
  nvme_queue_t queue;
  nvme_cmd_t   sq[QDEPTH];
  nvme_cpl_t   cq[QDEPTH];
  UINT32       sq_db;
  UINT32       cq_db;
  nvme_cmd_t   cmd;
} rig_t;

static void rig_init(rig_t *r) {
  memset(r, 0, sizeof(*r));
  r->queue.sq = r->sq;
  r->queue.cq = r->cq;
  r->queue.sq_db = &r->sq_db;
  r->queue.cq_db = &r->cq_db;
  r->queue.depth = QDEPTH;
  r->queue.phase = 1u; /* the first lap of a fresh queue expects phase 1 */
  r->cmd.opcode = 0x02u;
}

int main(void) {
  static rig_t r;
  UINT32 cq_db_writes;

  /* --- a failing command still frees its slot ------------------------- */
  rig_init(&r);
  r.cq[0].status = cpl(1u, 1u); /* status field 1: the drive refused it */
  r.cq[1].status = cpl(0u, 1u); /* the next command completes normally */
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);
  CHECK(r.queue.cq_head == 1u);
  CHECK(r.cq_db == 1u);         /* head was published to the controller */
  CHECK(r.queue.phase == 1u);   /* no wrap yet */
  /* The old code left cq_head at 0 and read the stale error a second time. */
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  CHECK(r.queue.cq_head == 2u);
  CHECK(r.cq_db == 2u);

  /* --- the SQ tail and its doorbell still advance --------------------- */
  CHECK(r.sq_db == 2u);
  CHECK(r.queue.sq_tail == 2u);
  CHECK(r.sq[1].opcode == 0x02u);

  /* --- a failure on the last slot of a lap flips the phase ------------ */
  rig_init(&r);
  cq_db_writes = 0;
  r.cq[0].status = cpl(0u, 1u);
  r.cq[1].status = cpl(0u, 1u);
  r.cq[2].status = cpl(0u, 1u);
  r.cq[3].status = cpl(1u, 1u); /* error on the slot before the wrap */
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);
  CHECK(r.queue.cq_head == 0u);
  CHECK(r.queue.phase == 0u);   /* wrapped: the next lap expects phase 0 */
  CHECK(r.cq_db == 0u);
  /* A fresh completion on the new lap must not be mistaken for an old one. */
  r.cq[0].status = cpl(0u, 0u);
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  CHECK(r.queue.cq_head == 1u);
  CHECK(r.cq_db == 1u);
  /* A stale entry from the previous lap is not a completion any more. */
  rig_init(&r);
  r.cq[0].status = cpl(0u, 1u);
  CHECK(nvme_submit(&r.queue, &r.cmd) == 0);
  r.queue.phase = 0u; /* pretend the last head advance was a wrap */
  r.cq[1].status = cpl(0u, 1u); /* still tagged with the old phase */
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1); /* timeout, not success */

  /* --- a failing command reports the status it saw -------------------- */
  (void)cq_db_writes;
  CHECK(nvme_cmd_errors >= 1u);

  /* --- a queue nobody set up reports an error, it does not fault ------- */
  /* nvme_submit writes a 64-byte command through queue->sq. When a block
   * device is probed with a queue whose pages were never mapped, that store
   * went straight through NULL and took the boot to the blue screen (QEMU:
   * #PF write cr2=0 at the sq store). Every missing piece has to come back as
   * a failed transfer instead. */
  rig_init(&r);
  r.queue.sq = NULL;
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);
  CHECK(r.sq_db == 0u);          /* nothing was told to the controller */
  CHECK(r.queue.sq_tail == 0u);  /* the ring did not advance either */

  rig_init(&r);
  r.queue.cq = NULL;
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);

  rig_init(&r);
  r.queue.depth = 0u;            /* rank % depth would divide by zero */
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);

  rig_init(&r);
  r.queue.sq_db = NULL;
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);

  rig_init(&r);
  r.queue.cq_db = NULL;
  CHECK(nvme_submit(&r.queue, &r.cmd) == -1);

  rig_init(&r);
  CHECK(nvme_submit(NULL, &r.cmd) == -1);
  CHECK(nvme_submit(&r.queue, NULL) == -1);

  printf("[NVME-TEST] %u checks passed\n", checks);
  return 0;
}
