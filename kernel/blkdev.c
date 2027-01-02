/**
 * Novus OS - block device abstraction, M2 Task 1 (extended in M3).
 *
 * This file defines the registration/transfer layer declared in
 * include/novus/block.h plus three backends: the M2 ramdisk, the M3 memory
 * image and the M3 firmware block device.
 *
 * Backend roadmap: M2 shipped only an in-RAM disk whose pages come from
 * the PMM and are reached through the direct physical map. M3 adds the
 * two backends the live/install story needs, and real host controllers
 * will follow in later milestones - an AHCI driver (PCI probe, ABAR/FIS
 * receive, command slots, DMA through the AHCI command list) and an
 * NVMe driver (PCI BAR mapping, admin queue setup, I/O
 * submission/completion queues, PRP lists). Each such driver will
 * implement only the two blk_read_fn/blk_write_fn hooks and call
 * blkdev_register(); every upper layer (partition scan, filesystem) is
 * written against this single abstraction and needs no change when the
 * hardware drivers land.
 *
 * The line that matters most in M3: firmware block devices are only
 * usable before ExitBootServices. They are registered with
 * BLKDEV_FLAG_BOOT_ONLY and blkdev_detach_boot_only() removes them just
 * before boot services are shut down, so the kernel stage can never
 * call through a protocol pointer that the firmware has invalidated.
 *
 * Ramdisk layout:
 * - Capacity up to 16 MiB == 4096 physical pages. Each page is taken
 *   individually from pmm_alloc_page(); its 32-bit page-frame number is
 *   stored in a static array, so the disk itself consumes no virtually
 *   contiguous mapping of its own.
 * - All access goes through phys_to_virt() (the PML4[256] direct map).
 *   A sector transfer is converted to a byte offset and is walked page
 *   by page, so requests that straddle 4096-byte page boundaries are
 *   handled as consecutive chunks with no alignment requirement on the
 *   caller buffer.
 */

#include "novus/block.h"
#include "kernel.h"
#include "mm.h"
#include "pmm.h"
#include "sched.h"

#define RD_PAGE_SIZE   4096ULL
#define RD_MAX_BYTES   (16ULL * 1024ULL * 1024ULL) /* 16 MiB */
#define RD_MAX_PAGES   (RD_MAX_BYTES / RD_PAGE_SIZE) /* 4096 pages */

/* ------------------------------------------------------------------ */
/* Registration layer: fixed device table                              */
/* ------------------------------------------------------------------ */

static blkdev_t *blkdev_table[BLKDEV_MAX_DEVICES];
static UINTN     blkdev_used;
/* Successful whole-disk transfers since boot, for the task manager. Only
 * non-partition devices are counted so a read through a partition view is
 * not counted twice (once for the view and once for the parent disk). */
static UINT64    g_blk_read_bytes;
static UINT64    g_blk_write_bytes;

/* Device names are short static strings; a local compare keeps this
 * file independent of a general string library. */
static int name_eq(const char *a, const char *b) {
  UINTN i = 0;

  if (a == NULL || b == NULL) {
    return 0;
  }
  while (a[i] != '\0' && a[i] == b[i]) {
    i++;
  }
  return a[i] == b[i];
}

int blkdev_register(blkdev_t *dev) {
  UINTN i;

  /* The table stores caller-owned device objects by pointer, so hardware
   * backends keep their descriptors in static storage for the registered
   * device's lifetime. */
  if (dev == NULL || dev->name == NULL) {
    return -1;
  }
  /* A block size the layer cannot express in 512-byte sectors would make
   * every caller above it silently mis-address the device. Refuse it here
   * rather than hand out a disk that reads the wrong bytes. */
  if (dev->block_size != 0 &&
      (dev->block_size % BLKDEV_SECTOR_SIZE != 0 ||
       dev->block_size > BLKDEV_BLOCK_MAX)) {
    kputs("[BLK] unsupported block size, rejected ");
    kputs(dev->name);
    kputs("\n");
    return -1;
  }
  /* Replace a device that was registered under the same name: the boot
   * stage probes once, but a re-probe must not leave two entries
   * claiming "uefi0". */
  for (i = 0; i < blkdev_used; i++) {
    if (blkdev_table[i] == dev) {
      return (int)i;
    }
    if (name_eq(blkdev_table[i]->name, dev->name)) {
      blkdev_table[i] = dev;
      return (int)i;
    }
  }
  if (blkdev_used >= BLKDEV_MAX_DEVICES) {
    kputs("[BLK] device table full, rejected ");
    kputs(dev->name);
    kputs("\n");
    return -1;
  }
  blkdev_table[blkdev_used] = dev;
  blkdev_used++;
  return (int)(blkdev_used - 1);
}

blkdev_t *blkdev_get(void) {
  if (blkdev_used == 0) {
    return NULL;
  }
  return blkdev_table[0];
}

blkdev_t *blkdev_get_by_name(const char *name) {
  UINTN i;

  if (name == NULL) {
    return NULL;
  }
  for (i = 0; i < blkdev_used; i++) {
    if (name_eq(blkdev_table[i]->name, name)) {
      return blkdev_table[i];
    }
  }
  return NULL;
}

UINTN blkdev_count(void) {
  return blkdev_used;
}

blkdev_t *blkdev_get_at(UINTN index) {
  if (index >= blkdev_used) {
    return NULL;
  }
  return blkdev_table[index];
}

int blkdev_registered(const blkdev_t *dev) {
  UINTN i;

  if (dev == NULL) {
    return 0;
  }
  for (i = 0; i < blkdev_used; i++) {
    if (blkdev_table[i] == dev) {
      return 1;
    }
  }
  return 0;
}

void blkdev_detach_boot_only(void) {
  UINTN i;
  UINTN kept = 0;

  for (i = 0; i < blkdev_used; i++) {
    if ((blkdev_table[i]->flags & BLKDEV_FLAG_BOOT_ONLY) != 0) {
      continue; /* firmware pointer, unusable from here on */
    }
    blkdev_table[kept] = blkdev_table[i];
    kept++;
  }
  blkdev_used = kept;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  if (dev == NULL || dev->read == NULL) {
    return -1;
  }
  if ((dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0) {
    return -1;
  }
  if (count == 0) {
    return 0;
  }
  /* Reject any [sector, sector + count) range past the device end. */
  if (sector > dev->sector_count ||
      (UINT64)count > dev->sector_count - sector) {
    return -1;
  }
  /* Mark the device busy before the transfer starts: an idle sweep running
   * on another context reads these fields, and seeing an old timestamp
   * while a transfer is already in flight is how a disk gets spun down in
   * the middle of a read. */
  dev->last_active_tick = sched_ticks();
  dev->power = BLKDEV_POWER_ACTIVE;
  {
    int rc = dev->read(dev->ctx, sector, count, buf);

    if (rc == 0 && (dev->flags & BLKDEV_FLAG_PARTITION) == 0) {
      g_blk_read_bytes += (UINT64)count * BLKDEV_SECTOR_SIZE;
    }
    return rc;
  }
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count,
                 const void *buf) {
  if (dev == NULL || dev->write == NULL) {
    return -1;
  }
  if ((dev->flags & (BLKDEV_FLAG_READONLY | BLKDEV_FLAG_MEDIA_GONE)) != 0) {
    return -1;
  }
  if (count == 0) {
    return 0;
  }
  if (sector > dev->sector_count ||
      (UINT64)count > dev->sector_count - sector) {
    return -1;
  }
  dev->last_active_tick = sched_ticks();
  dev->power = BLKDEV_POWER_ACTIVE;
  {
    int rc = dev->write(dev->ctx, sector, count, buf);

    if (rc == 0 && (dev->flags & BLKDEV_FLAG_PARTITION) == 0) {
      g_blk_write_bytes += (UINT64)count * BLKDEV_SECTOR_SIZE;
    }
    return rc;
  }
}

/* ---- automatic spin-down ---------------------------------------------- */

/* The scheduler runs at 100 Hz (net.c and net_dhcp.c both read a tick as
 * ten milliseconds), so an idle timeout in seconds converts exactly. */
#define BLKDEV_TICKS_PER_SECOND 100u

static UINT32 g_idle_seconds = BLKDEV_IDLE_SECONDS_DEFAULT;
/* One shot per device per boot, so a backend that refuses the spin-down
 * says so once instead of every second. */
static UINT32 g_spin_fail_mask;

void blkdev_set_idle_timeout(UINT32 seconds) { g_idle_seconds = seconds; }

void blkdev_io_stats(UINT64 *read_bytes, UINT64 *write_bytes) {
  if (read_bytes != NULL) {
    *read_bytes = g_blk_read_bytes;
  }
  if (write_bytes != NULL) {
    *write_bytes = g_blk_write_bytes;
  }
}

UINT32 blkdev_idle_timeout(void) { return g_idle_seconds; }

void blkdev_idle_sweep(int irq_context) {
  UINT64 now;
  UINT64 idle_ticks;
  UINTN  i;

  if (g_idle_seconds == 0u) {
    return;
  }
  now = sched_ticks();
  idle_ticks = (UINT64)g_idle_seconds * BLKDEV_TICKS_PER_SECOND;
  for (i = 0; i < blkdev_used; i++) {
    blkdev_t *dev = blkdev_table[i];

    /* Firmware devices are detached before this can run, but a device
     * flagged boot-only must never be poked through a stale pointer. */
    if (dev->powerdown == NULL ||
        (dev->flags & (BLKDEV_FLAG_READONLY | BLKDEV_FLAG_BOOT_ONLY)) != 0) {
      continue;
    }
    if (irq_context != 0 && dev->power_irq_safe == 0) {
      continue; /* USB BOT: task context only */
    }
    if (dev->power != BLKDEV_POWER_ACTIVE) {
      continue; /* already at rest, or the state is not known */
    }
    if (now - dev->last_active_tick < idle_ticks) {
      continue;
    }
    /* Diagnostics, printed at most once per device per boot: which disk
     * qualified and whether the backend accepted the command. A drive that
     * aborts STANDBY IMMEDIATE would otherwise spin forever with no
     * evidence in the log. */
    if (blkdev_powerdown(dev) != 0) {
      if ((g_spin_fail_mask & (1u << i)) == 0u) {
        g_spin_fail_mask |= (1u << i);
        kputs("[BLK] spin-down refused by ");
        kputs(dev->name);
        kputs("\n");
      }
      continue;
    }
    /* The command completing is the whole story here: CHECK POWER MODE is
     * a PIO-data request that many controllers (QEMU's IDE among them)
     * answer without a data block, so reading a state back would either
     * stall for the whole polling timeout or report a stale byte as
     * "still active" and have the sweep re-issue STOP every second. */
    dev->power = BLKDEV_POWER_STANDBY;
    kputs("[BLK] spun down ");
    kputs(dev->name);
    kputs(" after ");
    kputs_hex((UINT64)g_idle_seconds);
    kputs("s idle\n");
  }
}

UINTN blkdev_standby_all(void) {
  UINTN stopped = 0;
  UINTN i;

  for (i = 0; i < blkdev_used; i++) {
    blkdev_t *dev = blkdev_table[i];

    if (dev->powerdown == NULL ||
        (dev->flags & (BLKDEV_FLAG_READONLY | BLKDEV_FLAG_BOOT_ONLY)) != 0) {
      continue;
    }
    /* Whatever is still in a write cache has to reach the medium before
     * the platter stops; the drive would keep the cache alive on standby,
     * but a machine that loses power next does not. */
    (void)blkdev_flush(dev);
    if (blkdev_powerdown(dev) == 0) {
      dev->power = BLKDEV_POWER_STANDBY;
      stopped++;
    }
  }
  return stopped;
}

typedef struct {
  blkdev_t *parent;
  UINT64 first_sector;
  UINT64 sector_count;
} blkpart_ctx_t;

static blkpart_ctx_t blkpart_ctx[BLKDEV_MAX_DEVICES];
static blkdev_t blkpart_dev[BLKDEV_MAX_DEVICES];
static char blkpart_name[BLKDEV_MAX_DEVICES][16];

/* Which static slot a device lives in, or -1. The firmware devices and the
 * partition views are both fixed pools, and every caller that has to reach
 * a backend's own context needs the same arithmetic; keeping it in two
 * helpers means the pointer-range comparison is written once per pool.
 *
 * The UEFI pool is declared here rather than next to its probe so this
 * predicate can see it; its contexts (uefi_ctx_t) live with the probe. */
static blkdev_t uefi_devs[BLKDEV_MAX_DEVICES];

static int uefi_slot(const blkdev_t *dev) {
  if (dev == NULL || dev < &uefi_devs[0] ||
      dev >= &uefi_devs[BLKDEV_MAX_DEVICES]) {
    return -1;
  }
  return (int)(dev - &uefi_devs[0]);
}

static int blkpart_slot(const blkdev_t *dev) {
  if (dev == NULL || dev < &blkpart_dev[0] ||
      dev >= &blkpart_dev[BLKDEV_MAX_DEVICES]) {
    return -1;
  }
  return (int)(dev - &blkpart_dev[0]);
}

static int blkpart_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  blkpart_ctx_t *part = (blkpart_ctx_t *)ctx;
  if (part == NULL || sector > part->sector_count ||
      (UINT64)count > part->sector_count - sector) {
    return -1;
  }
  return blkdev_read(part->parent, part->first_sector + sector, count, buf);
}

static int blkpart_write(void *ctx, UINT64 sector, UINTN count,
                         const void *buf) {
  blkpart_ctx_t *part = (blkpart_ctx_t *)ctx;
  if (part == NULL || sector > part->sector_count ||
      (UINT64)count > part->sector_count - sector) {
    return -1;
  }
  return blkdev_write(part->parent, part->first_sector + sector, count, buf);
}

/* Flush the backing device, not just the partition view. */
static int blkpart_flush(void *ctx) {
  blkpart_ctx_t *part = (blkpart_ctx_t *)ctx;
  if (part == NULL) {
    return -1;
  }
  return blkdev_flush(part->parent);
}

blkdev_t *blkdev_partition_init(const char *name, blkdev_t *parent,
                                UINT64 first_sector, UINT64 sector_count) {
  UINTN name_len = 0;
  UINTN slot = BLKDEV_MAX_DEVICES;
  UINTN i;
  UINT32 spb;
  blkpart_ctx_t *ctx;
  blkdev_t *dev;

  /* Partition offsets use the public 512-byte sector unit, but a view
   * must begin and end on parent-block boundaries for whole-block devices.
   * Otherwise a partition edge could split a parent's physical block. */
  if (name == NULL || parent == NULL || sector_count == 0 ||
      first_sector > parent->sector_count ||
      sector_count > parent->sector_count - first_sector) {
    return NULL;
  }
  spb = blkdev_sectors_per_block(parent);
  if (spb == 0 || first_sector % spb != 0 || sector_count % spb != 0) {
    return NULL;
  }
  while (name[name_len] != '\0' && name_len < sizeof(blkpart_name[0]) - 1u) {
    name_len++;
  }
  if (name[name_len] != '\0') {
    return NULL;
  }
  /* Reuse released slots: a stick pulled and re-plugged many times in one
   * boot must not run out of the fixed partition pool. */
  for (i = 0; i < BLKDEV_MAX_DEVICES; i++) {
    if (blkpart_dev[i].read == NULL) {
      slot = i;
      break;
    }
  }
  if (slot >= BLKDEV_MAX_DEVICES) {
    return NULL;
  }
  for (i = 0; i < name_len; i++) {
    blkpart_name[slot][i] = name[i];
  }
  blkpart_name[slot][name_len] = '\0';
  ctx = &blkpart_ctx[slot];
  dev = &blkpart_dev[slot];
  ctx->parent = parent;
  ctx->first_sector = first_sector;
  ctx->sector_count = sector_count;
  dev->name = blkpart_name[slot];
  dev->sector_count = sector_count;
  dev->block_size = blkdev_block_size(parent);
  dev->flags = BLKDEV_FLAG_PARTITION |
               (parent->flags & (BLKDEV_FLAG_READONLY |
                                 BLKDEV_FLAG_REMOVABLE |
                                 BLKDEV_FLAG_BOOT_ONLY |
                                 BLKDEV_FLAG_USB |
                                 BLKDEV_FLAG_MEDIA_GONE));
  /* Carry these parent restrictions into the view so detach/lookup policy
   * sees the same lifetime and write constraints as the parent device.
   * The partition view must not weaken the owner's hardware policy. */
  dev->ctx = ctx;
  dev->read = blkpart_read;
  dev->write = blkpart_write;
  dev->flush = blkpart_flush;
  if (blkdev_register(dev) < 0) {
    memset(ctx, 0, sizeof(*ctx));
    memset(dev, 0, sizeof(*dev));
    memset(blkpart_name[slot], 0, sizeof(blkpart_name[0]));
    return NULL;
  }
  return dev;
}

int blkdev_release(blkdev_t *dev) {
  UINTN i;
  UINTN j;

  if (dev == NULL) {
    return -1;
  }
  for (i = 0; i < blkdev_used; i++) {
    if (blkdev_table[i] == dev) {
      break;
    }
  }
  if (i >= blkdev_used) {
    return -1;
  }
  /* A whole disk cannot be retired while views carved from it still sit in
   * the table: they would point at zeroed partition storage and keep the
   * old medium reachable under another name. Drop those first. */
  if ((dev->flags & BLKDEV_FLAG_PARTITION) == 0) {
    for (;;) {
      blkdev_t *child = NULL;

      for (i = 0; i < blkdev_used; i++) {
        blkdev_t *cand = blkdev_table[i];

        if (cand != dev &&
            (cand->flags & BLKDEV_FLAG_PARTITION) != 0) {
          int idx = blkpart_slot(cand);

          if (idx >= 0 && blkpart_ctx[idx].parent == dev) {
            child = cand;
            break;
          }
        }
      }
      if (child == NULL) {
        break;
      }
      (void)blkdev_release(child);
    }
    for (i = 0; i < blkdev_used; i++) {
      if (blkdev_table[i] == dev) {
        break;
      }
    }
    if (i >= blkdev_used) {
      return -1;
    }
  }
  for (j = i; j + 1u < blkdev_used; j++) {
    blkdev_table[j] = blkdev_table[j + 1u];
  }
  blkdev_table[--blkdev_used] = NULL;

  /* Detach the backing slot so it can be handed out again. */
  {
    int idx = blkpart_slot(dev);

    if (idx >= 0) {
      memset(&blkpart_ctx[idx], 0, sizeof(blkpart_ctx[idx]));
      memset(blkpart_name[idx], 0, sizeof(blkpart_name[idx]));
      memset(&blkpart_dev[idx], 0, sizeof(blkpart_dev[idx]));
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Ramdisk backend                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
  UINT64 page_count;
  UINT32 pfn[RD_MAX_PAGES]; /* physical page-frame numbers (phys/4096) */
} ramdisk_ctx_t;

static ramdisk_ctx_t ramdisk_ctx; /* .bss: 16 KiB PFN table + counter */
static blkdev_t      ramdisk_dev;

/* Core transfer walk. `is_write` selects memcpy direction; the host
 * buffer is typed as void* and only read when is_write != 0. */
static int ramdisk_xfer(ramdisk_ctx_t *rd, UINT64 sector, UINTN count,
                        void *host, int is_write) {
  UINT64 offset = sector * (UINT64)BLKDEV_SECTOR_SIZE;
  UINT64 remaining = (UINT64)count * (UINT64)BLKDEV_SECTOR_SIZE;
  UINT8 *dst_or_src = (UINT8 *)host;

  while (remaining > 0) {
    UINT64 page_idx = offset / RD_PAGE_SIZE;
    UINT64 page_off = offset % RD_PAGE_SIZE;
    UINT64 chunk = RD_PAGE_SIZE - page_off;
    UINT64 phys;
    UINT8 *page_va;

    if (chunk > remaining) {
      chunk = remaining;
    }
    if (page_idx >= rd->page_count) {
      return -1; /* defensive: range was already validated above */
    }

    phys = (UINT64)rd->pfn[page_idx] * RD_PAGE_SIZE;
    page_va = (UINT8 *)phys_to_virt(phys) + page_off;

    if (is_write) {
      memcpy(page_va, dst_or_src, chunk);
    } else {
      memcpy(dst_or_src, page_va, chunk);
    }

    dst_or_src += chunk;
    offset += chunk;
    remaining -= chunk;
  }
  return 0;
}

static int ramdisk_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  ramdisk_ctx_t *rd = (ramdisk_ctx_t *)ctx;
  if (rd == NULL) {
    return -1;
  }
  return ramdisk_xfer(rd, sector, count, buf, 0);
}

static int ramdisk_write(void *ctx, UINT64 sector, UINTN count,
                         const void *buf) {
  ramdisk_ctx_t *rd = (ramdisk_ctx_t *)ctx;
  if (rd == NULL) {
    return -1;
  }
  /* ramdisk_xfer only reads the host pointer in write mode. */
  return ramdisk_xfer(rd, sector, count, (void *)buf, 1);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  UINT64 page_count;
  UINT64 i;

  if (bytes == 0 || bytes > RD_MAX_BYTES ||
      (bytes & (RD_PAGE_SIZE - 1)) != 0) {
    return NULL;
  }
  page_count = bytes / RD_PAGE_SIZE;

  /* Allocate backing pages one at a time from the PMM. */
  for (i = 0; i < page_count; i++) {
    void *phys = pmm_alloc_page();
    if (phys == NULL) {
      /* Exhausted: hand every previously allocated page back. */
      UINT64 j;
      for (j = 0; j < i; j++) {
        pmm_free_page((void *)((UINT64)ramdisk_ctx.pfn[j] * RD_PAGE_SIZE));
        ramdisk_ctx.pfn[j] = 0;
      }
      ramdisk_ctx.page_count = 0;
      return NULL;
    }
    ramdisk_ctx.pfn[i] = (UINT32)((UINT64)phys / RD_PAGE_SIZE);
  }
  ramdisk_ctx.page_count = page_count;

  ramdisk_dev.name = "ramdisk";
  ramdisk_dev.sector_count = bytes / (UINT64)BLKDEV_SECTOR_SIZE;
  ramdisk_dev.block_size = BLKDEV_SECTOR_SIZE; /* memory: any granularity */
  ramdisk_dev.flags = 0; /* writable, non-removable, survives EBS */
  ramdisk_dev.ctx = &ramdisk_ctx;
  ramdisk_dev.read = ramdisk_read;
  ramdisk_dev.write = ramdisk_write;

  if (blkdev_register(&ramdisk_dev) < 0) {
    return NULL;
  }
  return &ramdisk_dev;
}

/* ------------------------------------------------------------------ */
/* Memory-image backend (M3, kernel stage)                             */
/* ------------------------------------------------------------------ */
/* The boot stage reads the live root off the EFI system partition into
 * reserved pages and publishes the range through shared memory; this
 * backend adopts it so the kernel can mount a filesystem without owning
 * a storage driver. The region is linearly mapped, so a transfer is one
 * memcpy - the page walk the ramdisk needs is unnecessary here. */

#define MEMIMG_MAX_DEVICES 2

typedef struct {
  UINT8  *base;  /* virtual address of the region */
  UINT64  bytes;
} memimg_ctx_t;

static memimg_ctx_t memimg_ctxs[MEMIMG_MAX_DEVICES];
static blkdev_t     memimg_devs[MEMIMG_MAX_DEVICES];
static UINTN        memimg_used;

static int memimg_xfer(memimg_ctx_t *m, UINT64 sector, UINTN count,
                       void *host, int is_write) {
  UINT64 offset = sector * (UINT64)BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * (UINT64)BLKDEV_SECTOR_SIZE;

  /* blkdev_read/write already range-check against sector_count, which
   * was derived from bytes; this is the belt-and-braces version. */
  if (m == NULL || m->base == NULL || offset + len > m->bytes) {
    return -1;
  }
  if (is_write) {
    memcpy(m->base + offset, host, len);
  } else {
    memcpy(host, m->base + offset, len);
  }
  return 0;
}

static int memimg_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  return memimg_xfer((memimg_ctx_t *)ctx, sector, count, buf, 0);
}

static int memimg_write(void *ctx, UINT64 sector, UINTN count,
                        const void *buf) {
  return memimg_xfer((memimg_ctx_t *)ctx, sector, count, (void *)buf, 1);
}

blkdev_t *blkdev_memimg_init_va(const char *name, void *base, UINT64 bytes) {
  memimg_ctx_t *m;
  blkdev_t     *d;
  UINT64        rounded;

  if (name == NULL || base == NULL || bytes == 0 ||
      memimg_used >= MEMIMG_MAX_DEVICES) {
    return NULL;
  }
  /* The published length is the file's byte count, not a sector multiple
   * (SYSTEM.IMG is 8 MiB today, but a future image may not be). The boot
   * stage allocated whole 4 KiB reserved pages, so rounding the window up
   * to the next sector only exposes padding inside memory it already owns. */
  rounded = (bytes + (UINT64)BLKDEV_SECTOR_SIZE - 1u) &
            ~((UINT64)BLKDEV_SECTOR_SIZE - 1u);

  m = &memimg_ctxs[memimg_used];
  d = &memimg_devs[memimg_used];

  m->base = (UINT8 *)base;
  m->bytes = rounded;

  d->name = name;
  d->sector_count = rounded / (UINT64)BLKDEV_SECTOR_SIZE;
  d->block_size = BLKDEV_SECTOR_SIZE; /* memory: any granularity */
  d->flags = 0;
  d->ctx = m;
  d->read = memimg_read;
  d->write = memimg_write;

  if (blkdev_register(d) < 0) {
    return NULL;
  }
  memimg_used++;
  return d;
}

blkdev_t *blkdev_memimg_init(const char *name, UINT64 phys_base,
                             UINT64 bytes) {
  if (bytes == 0) {
    return NULL;
  }
  return blkdev_memimg_init_va(name, phys_to_virt(phys_base), bytes);
}

/* ------------------------------------------------------------------ */
/* Firmware block-device backend (M3, boot stage only)                 */
/* ------------------------------------------------------------------ */
/* Every entry is BLKDEV_FLAG_BOOT_ONLY: the hooks call
 * EFI_BLOCK_IO_PROTOCOL, which the firmware tears down at
 * ExitBootServices. blkdev_detach_boot_only() removes them before that
 * happens, so the kernel stage never sees one.
 *
 * MediaId is re-read on every transfer rather than cached: it changes
 * whenever the media does, and using a stale id makes the firmware
 * reject the request. */

typedef struct {
  EFI_BLOCK_IO_PROTOCOL *bio;
} uefi_ctx_t;

static uefi_ctx_t uefi_ctxs[BLKDEV_MAX_DEVICES];
/* uefi_devs is declared above, where uefi_slot() can see it. */

static const char *const uefi_names[BLKDEV_MAX_DEVICES] = {
    "uefi0",  "uefi1",  "uefi2",  "uefi3",  "uefi4",  "uefi5",
    "uefi6",  "uefi7",  "uefi8",  "uefi9",  "uefi10", "uefi11",
    "uefi12", "uefi13", "uefi14", "uefi15"};

/* One hardware block of scratch space. The firmware only moves whole
 * blocks, so a request that starts or ends in the middle of one - which
 * is what reading a 512-byte sector out of a 4Kn disk looks like - has to
 * go through here: the block comes in, the wanted part is taken out of it
 * or patched into it, and on a write the block goes back. Sized for
 * BLKDEV_BLOCK_MAX, the largest block this layer accepts. */
static UINT8 uefi_bounce[BLKDEV_BLOCK_MAX];

/* Move `count` 512-byte sectors to/from `buf`, in whatever block size the
 * device speaks. MediaId is re-read on every call rather than cached: it
 * changes whenever the media does, and a stale id makes the firmware
 * refuse the request. */
static int uefi_xfer(uefi_ctx_t *u, UINT64 sector, UINTN count, void *buf,
                     int is_write) {
  UINT32       block;
  UINT64       byte_off;
  UINT64       bytes;
  UINT8       *p = (UINT8 *)buf;
  UINT64       done = 0;

  if (u == NULL || u->bio == NULL || u->bio->Media == NULL) {
    return -1;
  }
  block = u->bio->Media->BlockSize;
  if (block == 0 || (block % BLKDEV_SECTOR_SIZE) != 0 ||
      block > BLKDEV_BLOCK_MAX) {
    return -1;
  }
  if (is_write && u->bio->Media->ReadOnly) {
    return -1;
  }
  bytes = (UINT64)count * (UINT64)BLKDEV_SECTOR_SIZE;
  if (bytes == 0) {
    return 0;
  }
  byte_off = sector * (UINT64)BLKDEV_SECTOR_SIZE;

  while (done < bytes) {
    UINT64      cur = byte_off + done;
    UINT64      blk = cur / block;
    UINT64      in_blk = cur % block;
    UINT64      chunk = block - in_blk;
    EFI_STATUS  status;
    UINTN       moved;

    if (chunk > bytes - done) {
      chunk = bytes - done;
    }

    if (in_blk == 0 && chunk == block) {
      /* Block-aligned head (or middle): hand whole blocks to the firmware in
       * one call. This is the common case - a filesystem reads in block-sized
       * runs - and it is the fast one. Cap the request: some firmware /
       * controller pairs silently truncate or drop the tail of large transfers,
       * so the first part succeeds while later sectors come back stale. The
       * cap used to be 8 KiB, which turned every payload read into hundreds of
       * small transfers and made a 8 MiB SYSTEM.IMG cost ~11 s on OVMF's IDE
       * path. 256 KiB is the size the payload reader asks for; a firmware
       * truncating that shows up immediately as a bad payload hash, not as a
       * subtly corrupt kernel. */
      UINTN cap_blocks = (UINTN)(262144ULL / block);
      if (cap_blocks == 0u) {
        cap_blocks = 1u;
      }
      moved = (UINTN)((bytes - done) / block);
      if (moved > cap_blocks) {
        moved = cap_blocks;
      }
      if (is_write) {
        status = u->bio->WriteBlocks(u->bio, u->bio->Media->MediaId, blk,
                                     moved * block, p + done);
      } else {
        status = u->bio->ReadBlocks(u->bio, u->bio->Media->MediaId, blk,
                                    moved * block, p + done);
      }
      if (EFI_ERROR(status)) {
        return -1;
      }
      done += (UINT64)moved * block;
      continue;
    }

    /* Partial block: read it, then read out of it or write back into it. */
    status = u->bio->ReadBlocks(u->bio, u->bio->Media->MediaId, blk, block,
                                uefi_bounce);
    if (EFI_ERROR(status)) {
      return -1;
    }
    if (is_write) {
      memcpy(uefi_bounce + in_blk, p + done, (UINTN)chunk);
      /* ReadBlocks/WriteBlocks take a non-const buffer; the block layer
       * guarantees the source is not modified. */
      status = u->bio->WriteBlocks(u->bio, u->bio->Media->MediaId, blk,
                                   block, uefi_bounce);
      if (EFI_ERROR(status)) {
        return -1;
      }
    } else {
      memcpy(p + done, uefi_bounce + in_blk, (UINTN)chunk);
    }
    done += chunk;
  }
  return 0;
}

static int uefi_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  return uefi_xfer((uefi_ctx_t *)ctx, sector, count, buf, 0);
}

static int uefi_write(void *ctx, UINT64 sector, UINTN count,
                      const void *buf) {
  return uefi_xfer((uefi_ctx_t *)ctx, sector, count, (void *)buf, 1);
}

static int uefi_boot_dev = -1;

int blkdev_uefi_boot_device(void) {
  return uefi_boot_dev;
}

/* The handle Novus was loaded from, so the probe can tell which device
 * is the boot medium. A firmware is free to answer with the volume the
 * loader came from rather than the whole disk, and either is fine: the
 * answer is only used to label a device in the log and to keep the
 * installer from writing over the medium it is running from. */
static EFI_HANDLE uefi_image_device(EFI_SYSTEM_TABLE *st, EFI_HANDLE image) {
  EFI_GUID                 lip_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
  EFI_LOADED_IMAGE_PROTOCOL *li = NULL;

  if (st == NULL || st->BootServices == NULL || image == NULL ||
      st->BootServices->OpenProtocol == NULL) {
    return NULL;
  }
  if (EFI_ERROR(st->BootServices->OpenProtocol(
          image, &lip_guid, (VOID **)&li, image, NULL,
          EFI_OPEN_PROTOCOL_GET_PROTOCOL)) ||
      li == NULL) {
    return NULL;
  }
  return li->DeviceHandle;
}

int blkdev_uefi_probe(EFI_SYSTEM_TABLE *st, EFI_HANDLE image) {
  EFI_GUID        guid = EFI_BLOCK_IO_PROTOCOL_GUID;
  EFI_HANDLE     *handles = NULL;
  EFI_HANDLE      boot_handle;
  EFI_STATUS      status;
  UINTN           count = 0;
  UINTN           i;
  UINTN           registered = 0;

  uefi_boot_dev = -1;
  if (st == NULL || st->BootServices == NULL ||
      st->BootServices->LocateHandleBuffer == NULL) {
    return 0;
  }
  boot_handle = uefi_image_device(st, image);

  /* Force the firmware to enumerate and connect every driver it can find
   * before we ask for handles. Without this, OVMF started from a CD-ROM
   * may never even create Block I/O handles for IDE/virtio disks that are
   * present but not part of the boot path. */
  if (st->BootServices->ConnectController != NULL) {
    st->BootServices->ConnectController(NULL, NULL, NULL, TRUE);
  }

  status = st->BootServices->LocateHandleBuffer(ByProtocol, &guid, NULL,
                                                &count, &handles);
  if (EFI_ERROR(status) || handles == NULL || count == 0) {
    return 0;
  }

  for (i = 0; i < count; i++) {
    EFI_BLOCK_IO_PROTOCOL *bio = NULL;
    uefi_ctx_t            *u;
    blkdev_t              *d;
    UINT32                 flags = BLKDEV_FLAG_BOOT_ONLY;

    /* Ask the firmware to bind every protocol driver that claims this
     * handle. For hard-disk and CD emulation this is what makes the
     * SimpleFileSystem protocol appear on the virtual disk, without it
     * the loader cannot read files even though Block I/O is already
     * there. */
    st->BootServices->ConnectController(handles[i], NULL, NULL, TRUE);
    status = st->BootServices->HandleProtocol(handles[i], &guid,
                                            (VOID **)&bio);
    if (EFI_ERROR(status) || bio == NULL || bio->Media == NULL) {
      continue;
    }
    if (!bio->Media->MediaPresent) {
      continue; /* no media in the drive */
    }
    /* Block sizes other than 512 are hardware, not an error: a 4Kn NVMe
     * namespace and an optical disc both work through uefi_xfer(), which
     * splits a 512-byte-sector request into whole device blocks. Devices
     * coarser than BLKDEV_BLOCK_MAX cannot be addressed at all and are
     * the only ones turned away here. */
    if (bio->Media->BlockSize == 0 ||
        (bio->Media->BlockSize % BLKDEV_SECTOR_SIZE) != 0 ||
        bio->Media->BlockSize > BLKDEV_BLOCK_MAX) {
      continue;
    }
    if (registered >= BLKDEV_MAX_DEVICES) {
      break;
    }
    if (bio->Media->ReadOnly) {
      flags |= BLKDEV_FLAG_READONLY;
    }
    if (bio->Media->RemovableMedia) {
      flags |= BLKDEV_FLAG_REMOVABLE;
    }
    if (bio->Media->LogicalPartition) {
      flags |= BLKDEV_FLAG_PARTITION;
    }

    u = &uefi_ctxs[registered];
    d = &uefi_devs[registered];
    u->bio = bio;

    d->name = uefi_names[registered];
    /* LastBlock counts hardware blocks; the table below counts 512-byte
     * sectors, so the two only agree when the block is 512 bytes. */
    d->sector_count = ((UINT64)bio->Media->LastBlock + 1u) *
                      (UINT64)(bio->Media->BlockSize / BLKDEV_SECTOR_SIZE);
    d->block_size = bio->Media->BlockSize;
    d->flags = flags;
    d->ctx = u;
    d->read = uefi_read;
    d->write = uefi_write;

    if (boot_handle != NULL && handles[i] == boot_handle) {
      uefi_boot_dev = (int)registered;
    }

    if (blkdev_register(d) < 0) {
      break;
    }
    registered++;
  }

  st->BootServices->FreePool(handles);
  return (int)registered;
}

/* B-47: whether a write to this device can be attempted at all.
 *
 * The flag word is not enough. OVMF publishes BlockIo handles whose Media
 * says ReadOnly for a pressed optical disc, and a boot stage that wrote to
 * one of those took the machine down with #GP before the kernel ever
 * started. So ask the backend that owns the medium: the firmware record for
 * a UEFI device, the parent's record for a partition view, and the flags
 * only for backends that have no medium record of their own. */
int blkdev_medium_writable(const blkdev_t *dev) {
  int slot;

  if (dev == 0 || dev->write == 0 ||
      (dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0) {
    return 0;
  }
  slot = uefi_slot(dev);
  if (slot >= 0) {
    uefi_ctx_t *u = &uefi_ctxs[slot];

    return (u->bio != 0 && u->bio->Media != 0 &&
            u->bio->Media->ReadOnly == 0) ? 1 : 0;
  }
  slot = blkpart_slot(dev);
  if (slot >= 0) {
    return blkdev_medium_writable(blkpart_ctx[slot].parent);
  }
  return ((dev->flags & BLKDEV_FLAG_READONLY) == 0) ? 1 : 0;
}

blkdev_t *blkdev_partition_parent(const blkdev_t *dev) {
  int slot = blkpart_slot(dev);

  if (slot < 0) {
    return 0;
  }
  return blkpart_ctx[slot].parent;
}
