#include <stdio.h>
#include <stdlib.h>
#include "novus/block.h"

/* Only the block layer's logging and scheduler clock are stubbed. */
void kputs(const char *s) { fputs(s, stdout); }
UINT64 sched_ticks(void) { return 1u; }
/* The host harness has no physmap; the block layer only needs an address
 * translation for the ramdisk backend's page walk. */
void *phys_to_virt(UINT64 phys) { return (void *)(UINTN)phys; }

static UINT32 checks;
#define CHECK(condition) do { \
  checks++; \
  if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
    exit(1); \
  } \
} while (0)

typedef struct {
  UINT32 calls;
  int rc;
} flush_probe_t;

static int probe_flush(void *ctx) {
  flush_probe_t *probe = (flush_probe_t *)ctx;
  probe->calls++;
  return probe->rc;
}

static int probe_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  (void)sector;
  (void)count;
  (void)buf;
  return 0;
}

static int probe_write(void *ctx, UINT64 sector, UINTN count,
                       const void *buf) {
  (void)ctx;
  (void)sector;
  (void)count;
  (void)buf;
  return 0;
}

int main(void) {
  static flush_probe_t probe;
  static blkdev_t disk = {
    .name = "testdisk", .sector_count = 128u, .block_size = 4096u,
    .ctx = &probe, .flush = probe_flush,
  };
  static blkdev_t readonly = {
    .name = "testro", .sector_count = 128u, .block_size = 512u,
    .flags = BLKDEV_FLAG_READONLY, .ctx = &probe, .flush = probe_flush,
  };
  static blkdev_t memory = {
    .name = "testmem", .sector_count = 128u, .block_size = 512u,
  };
  static blkdev_t stats = {
    .name = "teststats", .sector_count = 128u, .block_size = 512u,
    .read = probe_read, .write = probe_write,
  };
  blkdev_t *part, *nested, *ro_part, *mem_part, *stats_part;
  UINT64 rb, wb, rb0, wb0;
  unsigned char io_buf[3u * BLKDEV_SECTOR_SIZE];

  CHECK(blkdev_register(&disk) >= 0);
  part = blkdev_partition_init("part", &disk, 8u, 64u);
  CHECK(part != NULL);
  CHECK(blkdev_flush(part) == 0);
  CHECK(probe.calls == 1u);
  probe.rc = -1;
  CHECK(blkdev_flush(part) == -1);
  CHECK(probe.calls == 2u);

  nested = blkdev_partition_init("nested", part, 8u, 16u);
  CHECK(nested != NULL);
  CHECK(blkdev_flush(nested) == -1);
  CHECK(probe.calls == 3u);
  probe.rc = 0;
  CHECK(blkdev_flush(nested) == 0);
  CHECK(probe.calls == 4u);

  CHECK(blkdev_register(&readonly) >= 0);
  ro_part = blkdev_partition_init("ropart", &readonly, 1u, 16u);
  CHECK(ro_part != NULL);
  CHECK((ro_part->flags & BLKDEV_FLAG_READONLY) != 0u);
  CHECK(blkdev_flush(ro_part) == 0);
  CHECK(probe.calls == 4u);

  CHECK(blkdev_register(&memory) >= 0);
  mem_part = blkdev_partition_init("mempart", &memory, 1u, 16u);
  CHECK(mem_part != NULL);
  CHECK(blkdev_flush(mem_part) == 0);
  CHECK(probe.calls == 4u);

  /* Whole-disk I/O accounting: a transfer through a partition view must
   * count exactly once (at the parent disk), and failed transfers must
   * not count at all. */
  CHECK(blkdev_register(&stats) >= 0);
  stats_part = blkdev_partition_init("statspart", &stats, 1u, 64u);
  CHECK(stats_part != NULL);
  blkdev_io_stats(&rb0, &wb0);
  CHECK(blkdev_read(stats_part, 0u, 3u, io_buf) == 0);
  CHECK(blkdev_write(stats_part, 4u, 2u, io_buf) == 0);
  blkdev_io_stats(&rb, &wb);
  CHECK(rb == rb0 + 3u * BLKDEV_SECTOR_SIZE);
  CHECK(wb == wb0 + 2u * BLKDEV_SECTOR_SIZE);
  CHECK(blkdev_read(stats_part, 64u, 1u, io_buf) == -1);
  CHECK(blkdev_write(ro_part, 0u, 1u, io_buf) == -1);
  blkdev_io_stats(&rb, &wb);
  CHECK(rb == rb0 + 3u * BLKDEV_SECTOR_SIZE);
  CHECK(wb == wb0 + 2u * BLKDEV_SECTOR_SIZE);
  printf("[BLK-TEST] %u checks passed\n", checks);
  return 0;
}
