/* Host-side check for the kernel half of open(O_APPEND): vfs_append_write().
 *
 * apps/src/sys.rs has defined O_APPEND as 0x400 for a long time and nothing
 * acted on it: SYS_OPEN took the flags, honoured bit 0 (create) and 0x200
 * (truncate), and dropped the rest, so every write of an O_APPEND descriptor
 * landed at offset 0 and rewrote the head of the file. The file never grew.
 * The shell's `>>` only looked correct because it seeked to the end itself.
 *
 * What this check requires:
 *   - the old write path (offset 0, what the ignored flag produced) really does
 *     replace the head - the damage is reproduced here, not assumed;
 *   - an append lands after the existing bytes and leaves them intact;
 *   - every append re-resolves the end, so two appends in a row both count and
 *     nothing is written over the first one;
 *   - the reported end is the new size, byte for byte;
 *   - a missing inode, a directory, and a read-only volume append nothing and
 *     change nothing;
 *   - the bytes survive a remount, so the append reached the medium.
 *
 * Build/run: scripts/vfs-append-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"
#include "vfs_mount.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define HEAD_LEN 32u
#define TAIL_LEN 16u

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 head[HEAD_LEN];
static UINT8 tail[TAIL_LEN];
static novusfs_fs_t fs;
static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  return (first + span <= BLOCKS) ? 1 : 0;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *bufout) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(bufout, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *bufin) {
  UINT64 block = sector / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium[block], bufin, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *d, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
    UINT32 bit;

    crc ^= *d++;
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
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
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

VOID novus_rs_sha256(const UINT8 *d, UINT64 len, UINT8 *out) {
  (void)d;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* ------------------------------------------------------------------ */

static UINT64 file_size(vfs_fs_t *view, UINT32 ino) {
  UINT64 size = 0;
  UINT16 mode = 0;

  if (view->stat(view, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE) {
    return (UINT64)-1;
  }
  return size;
}

int main(void) {
  blkdev_t dev = {
    .name = "vfs-append", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  vfs_fs_t *view;
  UINT8 back[HEAD_LEN + 3u * TAIL_LEN];
  UINT32 ino, dir_ino;
  UINT64 end = 0;
  UINT32 i;

  memset(medium, 0, sizeof(medium));
  for (i = 0; i < HEAD_LEN; i++) {
    head[i] = (UINT8)('A' + (i % 26u));
  }
  for (i = 0; i < TAIL_LEN; i++) {
    tail[i] = (UINT8)(0xF0u + i);
  }

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);
  vfs_set_root(view);

  CHECK(vfs_write_file(view, "/log", head, HEAD_LEN) == 0);
  ino = vfs_lookup_path(view, "/log");
  CHECK(ino != 0u);
  CHECK(file_size(view, ino) == HEAD_LEN);

  /* The bug, reproduced: the ignored flag left the descriptor at offset 0, so
   * the "append" replaced the head and the file stayed HEAD_LEN bytes. */
  CHECK(view->write(view, ino, 0, tail, TAIL_LEN) == (INT64)TAIL_LEN);
  CHECK(file_size(view, ino) == HEAD_LEN);
  memset(back, 0, sizeof(back));
  CHECK(view->read(view, ino, 0, back, HEAD_LEN) == (INT64)HEAD_LEN);
  CHECK(memcmp(back, tail, TAIL_LEN) == 0); /* head gone */
  CHECK(memcmp(back + TAIL_LEN, head + TAIL_LEN, HEAD_LEN - TAIL_LEN) == 0);

  /* Put the file back the way it was and append for real. */
  CHECK(vfs_write_file(view, "/log", head, HEAD_LEN) == 0);
  end = 0xDEADu;
  CHECK(vfs_append_write(view, ino, tail, TAIL_LEN, &end) == (INT64)TAIL_LEN);
  CHECK(end == (UINT64)HEAD_LEN + TAIL_LEN);
  CHECK(file_size(view, ino) == (UINT64)HEAD_LEN + TAIL_LEN);
  memset(back, 0, sizeof(back));
  CHECK(view->read(view, ino, 0, back, HEAD_LEN + TAIL_LEN) ==
        (INT64)(HEAD_LEN + TAIL_LEN));
  CHECK(memcmp(back, head, HEAD_LEN) == 0);          /* head still there */
  CHECK(memcmp(back + HEAD_LEN, tail, TAIL_LEN) == 0); /* bytes are last */

  /* A second append has to land after the first one, not over it: the end is
   * resolved per call, not remembered from the descriptor. */
  end = 0xDEADu;
  CHECK(vfs_append_write(view, ino, head, HEAD_LEN, &end) == (INT64)HEAD_LEN);
  CHECK(end == (UINT64)HEAD_LEN * 2u + TAIL_LEN);
  CHECK(file_size(view, ino) == (UINT64)HEAD_LEN * 2u + TAIL_LEN);
  memset(back, 0, sizeof(back));
  CHECK(view->read(view, ino, 0, back, HEAD_LEN * 2u + TAIL_LEN) ==
        (INT64)(HEAD_LEN * 2u + TAIL_LEN));
  CHECK(memcmp(back, head, HEAD_LEN) == 0);
  CHECK(memcmp(back + HEAD_LEN, tail, TAIL_LEN) == 0);
  CHECK(memcmp(back + HEAD_LEN + TAIL_LEN, head, HEAD_LEN) == 0);

  /* Nothing may be appended to a missing inode, a directory, or a read-only
   * volume - and `end` must not be touched on failure. */
  end = 0xDEADu;
  CHECK(vfs_append_write(view, 0u, tail, TAIL_LEN, &end) < 0);
  CHECK(end == 0u);
  end = 0xDEADu;
  CHECK(vfs_append_write(view, 0u, NULL, TAIL_LEN, &end) < 0);
  CHECK(vfs_mkdir_path(view, "/d") == 0);
  dir_ino = vfs_lookup_path(view, "/d");
  CHECK(dir_ino != 0u);
  CHECK(vfs_append_write(view, dir_ino, tail, TAIL_LEN, NULL) < 0);
  view->readonly = 1u;
  CHECK(vfs_append_write(view, ino, tail, TAIL_LEN, NULL) < 0);
  view->readonly = 0u;
  CHECK(file_size(view, ino) == (UINT64)HEAD_LEN * 2u + TAIL_LEN);

  /* The append reached the medium, not just the mount's memory. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  memset(back, 0, sizeof(back));
  CHECK(view->read(view, vfs_lookup_path(view, "/log"), 0, back,
                   HEAD_LEN * 2u + TAIL_LEN) ==
        (INT64)(HEAD_LEN * 2u + TAIL_LEN));
  CHECK(memcmp(back + HEAD_LEN + TAIL_LEN, head, HEAD_LEN) == 0);

  if (failures != 0u) {
    fprintf(stderr, "%u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("vfs-append: %u checks, 0 failures\n", checks);
  return 0;
}
