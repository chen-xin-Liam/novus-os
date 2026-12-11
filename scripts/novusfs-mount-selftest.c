/* Host-side check for how a NovusFS session begins and ends.
 *
 * novusfs_super_read() starts with memset(fs, 0, ...).  That is safe for an
 * uninitialised struct, but it silently dropped the scratch buffers of a
 * session that was still live: novusfs_format() leaves the volume mounted,
 * the updaters' "format the volume, then mount it" sequence is a perfectly
 * natural thing to write, and every one of those leaked 20 KiB of kernel
 * heap (scratch, blkbuf, walbuf, crcbuf and bmapbuf) while the second buffer set
 * took over the same device.
 *
 * The allocator below counts outstanding allocations, so the leak is a
 * number in this run instead of a report from an external tool:
 *
 *   format          -> 5 live
 *   mount (live fs) -> -1, still 5 live
 *   unmount         -> 0 live
 *   mount           -> 5 live, data still readable
 *   mount again     -> -1, still 5 live
 *   unmount twice   -> 0 live
 *
 * and a format that dies half way through (the stub starts refusing writes)
 * has to leave 0 live as well, because the failure path now tears the
 * session down.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u      /* 4 MiB */
#define TINY_BLOCKS 64u   /* below NOVUSFS_MIN_TOTAL_BLOCKS */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;

/* Outstanding allocations and a write budget that lets a format fail on
 * purpose after it has already allocated its buffers. */
static long live_allocs;
static long write_budget = -1; /* < 0: unlimited */
static long g_writes;          /* writes the stub actually carried out */

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

static void *counting_alloc(UINT64 bytes) {
  void *p = malloc((size_t)bytes);
  if (p != NULL) {
    live_allocs++;
  }
  return p;
}

static void counting_free(void *p) {
  if (p != NULL) {
    live_allocs--;
  }
  free(p);
}

/* The test's own serial output goes through stdio; the kernel's kmalloc is
 * unused here but the FS references it through the default allocator. */
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % NOVUSFS_SECTORS_PER_BLOCK != 0) {
    return 0;
  }
  first = sector / NOVUSFS_SECTORS_PER_BLOCK;
  span = ((UINT64)count + NOVUSFS_SECTORS_PER_BLOCK - 1u) /
         NOVUSFS_SECTORS_PER_BLOCK;
  return first + span <= BLOCKS;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  if (write_budget == 0) {
    return -1;
  }
  if (write_budget > 0) {
    write_budget--;
  }
  g_writes++;
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0) {
    UINT32 bit;
    crc ^= *buf++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  for (UINT64 i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;
    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  (void)data;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

static const char *kPayload = "mount/unmount must not leak";
static const UINT64 kPayloadLen = 28u;

int main(void) {
  blkdev_t dev = {
    .name = "mounttest",
    .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  blkdev_t tiny = {
    .name = "tiny",
    .sector_count = TINY_BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT8 buf[64];
  UINT32 ino;
  long writes_for_format = 0;

  novusfs_set_allocator(counting_alloc, counting_free);

  /* 1. format allocates exactly one set of five buffers. */
  CHECK(novusfs_format(&fs, &dev) == 0);
  CHECK(fs.mounted == 1);
  CHECK(live_allocs == 5);

  ino = novusfs_creat(&fs, fs.sb.root_inode, "a.txt");
  CHECK(ino != 0);
  CHECK(novusfs_write(&fs, ino, 0, kPayload, kPayloadLen) == (INT64)kPayloadLen);

  /* 2. A second mount on the live session is refused, and the refusal is
   *    not allowed to disturb either the buffers or the mounted volume. */
  CHECK(novusfs_mount(&fs, &dev) == -1);
  CHECK(live_allocs == 5);
  CHECK(fs.mounted == 1);
  CHECK(novusfs_read(&fs, ino, 0, buf, kPayloadLen) == (INT64)kPayloadLen);
  CHECK(memcmp(buf, kPayload, (size_t)kPayloadLen) == 0);

  /* 3. unmount hands all five back; it is idempotent. */
  novusfs_unmount(&fs);
  CHECK(live_allocs == 0);
  CHECK(fs.mounted == 0);
  novusfs_unmount(&fs);
  CHECK(live_allocs == 0);

  /* 4. A real mount allocates one set, finds the file, and refuses a second
   *    mount on top of itself. */
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(live_allocs == 5);
  ino = novusfs_lookup_path(&fs, fs.sb.root_inode, "/a.txt");
  CHECK(ino != 0);
  memset(buf, 0, sizeof(buf));
  CHECK(novusfs_read(&fs, ino, 0, buf, kPayloadLen) == (INT64)kPayloadLen);
  CHECK(memcmp(buf, kPayload, (size_t)kPayloadLen) == 0);
  CHECK(novusfs_mount(&fs, &dev) == -1);
  CHECK(live_allocs == 5);
  novusfs_unmount(&fs);
  CHECK(live_allocs == 0);

  /* 5. Repeated session cycles keep the count flat (this is the shape the
   *    old code grew by one buffer set per cycle). */
  for (int i = 0; i < 8; i++) {
    CHECK(novusfs_mount(&fs, &dev) == 0);
    CHECK(live_allocs == 5);
    novusfs_unmount(&fs);
    CHECK(live_allocs == 0);
  }

  /* 6. A volume too small to format fails before allocating anything. */
  CHECK(novusfs_format(&fs, &tiny) == -1);
  CHECK(live_allocs == 0);
  CHECK(fs.mounted == 0);

  /* 7. A format that dies after the layout (the stub starts refusing writes
   *    at the point where the root tree is being seeded) must not leave the
   *    session - and its five buffers - behind. */
  write_budget = -1;
  g_writes = 0;
  CHECK(novusfs_format(&fs, &dev) == 0);
  writes_for_format = g_writes;
  novusfs_unmount(&fs);
  CHECK(live_allocs == 0);
  CHECK(writes_for_format > 8);

  write_budget = writes_for_format - 2;
  CHECK(novusfs_format(&fs, &dev) == -1);
  CHECK(live_allocs == 0);
  CHECK(fs.mounted == 0);
  write_budget = -1;

  /* 8. The struct is still usable after that failure. */
  CHECK(novusfs_format(&fs, &dev) == 0);
  CHECK(live_allocs == 5);
  novusfs_unmount(&fs);
  CHECK(live_allocs == 0);

  printf("[MOUNT-TEST] %u checks, %u failures, live_allocs=%ld, format writes=%ld\n",
         checks, failures, live_allocs, writes_for_format);
  return failures == 0 ? 0 : 1;
}
