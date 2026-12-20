/* Host-side check for "." and ".." in the path walk.
 *
 * VFS_PATH_MAX resolution used to hand "." and ".." to the back end as
 * ordinary names, so whether "/a/.." reached the parent depended on the
 * medium carrying a ".." record: NovusFS, ext4 and NTFS write them, a
 * FAT/exFAT root has none (ISO9660 spells ".." as record 0x2A). The same
 * address therefore resolved on one volume and answered "no such directory"
 * on the next, and a mount point was a one-way door for anything walking up.
 *
 * What this check requires:
 *   - the walk resolves "." and ".." itself: with a back end whose lookup
 *     refuses both names (counted, must stay 0) every path still resolves;
 *   - "/a/.." is the root, "/../.." stays at the root, "/a/./b" is /a/b,
 *     and repeated separators are folded;
 *   - ".." at a mount point leaves the mounted volume and lands in the
 *     volume that holds the mount, which is the whole point of a mount;
 *   - ordinary names still go to the back end, so the gate is not
 *     "resolve nothing".
 *
 * Build/run: scripts/vfs-dotpath-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"
#include "vfs_mount.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)

/* Two volumes, so the mounts have something to be two of. */
#define BLOCKS2 512u
static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 medium2[BLOCKS2][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static vfs_fs_t *view;
static UINT32 (*g_real_lookup)(vfs_fs_t *, UINT32, const char *);
/* vfs_novusfs_wrap() hands out one shared static view, so the real
 * lookup is pinned here instead of being read back later. */
static UINT32 checks, failures;
static UINT64 bad_device_calls;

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

/* The device stub serves whichever volume the caller opened: the block array
 * is picked from the block device, not from a single global, or the second
 * volume's writes land in the first one's sectors. */
static UINT8 *blk_block(blkdev_t *d, UINT64 block) {
  if (d != NULL && d->sector_count == (UINT64)BLOCKS2 * SEC) {
    return medium2[block];
  }
  return medium[block];
}

static UINT64 blk_blocks(blkdev_t *d) {
  return (d != NULL && d->sector_count == (UINT64)BLOCKS2 * SEC) ? BLOCKS2
                                                                : BLOCKS;
}

static int stub_range_ok(blkdev_t *d, UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    bad_device_calls++;
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  if (first + span > blk_blocks(d)) {
    bad_device_calls++;
    return 0;
  }
  return 1;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *bufout) {
  UINT64 block = sector / SEC;

  if (!stub_range_ok(d, sector, count)) {
    return -1;
  }
  memcpy(bufout, blk_block(d, block), NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *bufin) {
  UINT64 block = sector / SEC;

  if (!stub_range_ok(d, sector, count)) {
    return -1;
  }
  memcpy(blk_block(d, block), bufin, NOVUSFS_BLOCK_SIZE);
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

static novusfs_fs_t fs2;
static UINT32 dot_calls;
static UINT32 name_calls;

/* A back end that behaves like a FAT root: it has no "." or ".." records, so
 * asking it for either is a miss. Everything else is the volume underneath. */
static UINT32 picky_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  if (name != NULL && name[0] == '.' &&
      (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
    dot_calls++;
    return 0;
  }
  name_calls++;
  return g_real_lookup(fs, dir, name);
}

int main(void) {
  blkdev_t dev = {
    .name = "vfs-dotpath", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  blkdev_t dev2 = {
    .name = "vfs-dotpath2", .sector_count = BLOCKS2 * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  vfs_fs_t proxy;
  vfs_fs_t sub;
  vfs_fs_t *out = NULL;
  UINT32 root_ino, a, b, keep, sub_root, d, e;

  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, &dev) != 0) {
    fprintf(stderr, "FAIL: could not format the 8 MiB volume\n");
    return 1;
  }
  novusfs_unmount(&fs);
  if (novusfs_mount(&fs, &dev) != 0) {
    fprintf(stderr, "FAIL: could not mount the 8 MiB volume\n");
    return 1;
  }
  view = vfs_novusfs_wrap(&fs);
  CHECK(view != NULL);
  g_real_lookup = view->lookup;
  vfs_set_root(view);

  CHECK(vfs_mkdir_path(view, "/a") == 0);
  CHECK(vfs_mkdir_path(view, "/a/b") == 0);
  CHECK(vfs_write_file(view, "/keep", "K", 1) == 0);
  root_ino = vfs_resolve_path("/", NULL);
  a = vfs_resolve_path("/a", NULL);
  b = vfs_resolve_path("/a/b", NULL);
  keep = vfs_resolve_path("/keep", NULL);
  CHECK(root_ino != 0u && a != 0u && b != 0u && keep != 0u);

  /* Swap the back end for one that cannot answer the dot names, the way a
   * FAT root cannot. Paths below still have to resolve. */
  proxy = *view;
  proxy.lookup = picky_lookup;
  vfs_set_root(&proxy);
  dot_calls = 0;
  name_calls = 0;

  CHECK(vfs_resolve_path("/a/b", NULL) == b);
  CHECK(vfs_resolve_path("/a/./b", NULL) == b);
  CHECK(vfs_resolve_path("//a//b", NULL) == b);
  CHECK(vfs_resolve_path("/a/..", NULL) == root_ino);
  CHECK(vfs_resolve_path("/a/b/../..", NULL) == root_ino);
  CHECK(vfs_resolve_path("/../..", NULL) == root_ino);
  CHECK(vfs_resolve_path("/a/../keep", NULL) == keep);
  /* vfs_root() hands back its own copy of the mounted view, so identify the
   * backend by the adapter and volume it points at, not by the address. */
  CHECK(vfs_resolve_path("/a/..", &out) == root_ino && out != NULL &&
        out->lookup == picky_lookup && out->ctx == proxy.ctx);
  CHECK(vfs_resolve_path("/a/nope", NULL) == 0u);
  CHECK(vfs_resolve_path("/a/b/../missing", NULL) == 0u);
  CHECK(vfs_lookup_path(&proxy, "/a/../keep") == keep);
  CHECK(vfs_lookup_path(&proxy, "/a/./b") == b);
  CHECK(vfs_lookup_path(&proxy, "/..") == root_ino);
  CHECK(vfs_lookup_path(&proxy, "/a/b/../..") == root_ino);
  CHECK(name_calls > 0u);
  CHECK(dot_calls == 0u);

  /* A second volume mounted at /disk0: ".." has to leave it. Before this,
   * "/disk0/.." asked the mounted volume for its own ".." and, on a volume
   * whose root has no such record, answered "no such directory" - the mount
   * was a one-way door for anything walking up. */
  memset(medium2, 0, sizeof(medium2));
  if (novusfs_format(&fs2, &dev2) != 0) {
    fprintf(stderr, "FAIL: could not format the second volume\n");
    return 1;
  }
  novusfs_unmount(&fs2);
  if (novusfs_mount(&fs2, &dev2) != 0) {
    fprintf(stderr, "FAIL: could not mount the second volume\n");
    return 1;
  }
  sub = *vfs_novusfs_wrap(&fs2);
  sub.lookup = picky_lookup;
  CHECK(sub.root != 0u);
  CHECK(vfs_mount_add("/disk0", &sub, "disk0", "novusfs", 0) == 0);
  CHECK(vfs_mkdir_path(&sub, "/d") == 0);
  CHECK(vfs_write_file(&sub, "/d/e", "E", 1) == 0);
  sub_root = sub.root;
  d = vfs_resolve_path("/disk0/d", NULL);
  e = vfs_resolve_path("/disk0/d/e", NULL);
  CHECK(d != 0u && e != 0u);

  CHECK(vfs_resolve_path("/disk0/d/..", &out) == sub_root && out != NULL &&
        out->ctx == sub.ctx);
  CHECK(vfs_resolve_path("/disk0/..", &out) == root_ino && out != NULL &&
        out->lookup == picky_lookup && out->ctx == proxy.ctx);
  CHECK(vfs_resolve_path("/disk0/d/../..", &out) == root_ino && out != NULL &&
        out->ctx == proxy.ctx);
  CHECK(vfs_resolve_path("/disk0/../a", &out) == a && out != NULL &&
        out->ctx == proxy.ctx);
  CHECK(vfs_resolve_path("/disk0/d/../../a/b", &out) == b && out != NULL &&
        out->ctx == proxy.ctx);
  CHECK(dot_calls == 0u);

  (void)vfs_mount_remove("/disk0");
  if (failures == 0) {
    printf("vfs-dotpath: %u checks, 0 failures\n", checks);
  }
  return (failures == 0) ? 0 : 1;
}
