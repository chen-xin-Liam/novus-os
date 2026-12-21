#include "../kernel/errno.h"
/* Host-side check for the VFS path-length gate.
 *
 * vfs_write_file() copies the path into a VFS_PATH_MAX buffer because
 * vfs_parent_path() splits that copy in place. The copy used to stop at the
 * buffer end silently, so a path one byte too long named its own *prefix*:
 * the write created - or overwrote - whatever entry sat at the shortened
 * name, and the caller was told the long name had been written. A path is
 * now refused (-5) instead of shortened, the same rule vfs_unlink_path()
 * and vfs_rename_path() already followed.
 *
 * vfs_mkdir_path() had the mirror-image hole: it walked components without
 * bounding the total, so it created /d/d/d/... past VFS_PATH_MAX - a tree
 * that no later lookup, write, unlink or rename can name, removable only
 * one component at a time from above. It refuses (-5) too.
 *
 * What this check requires, in order:
 *   - a path of exactly VFS_PATH_MAX-1 bytes still writes and reads back;
 *   - a path one byte longer is refused, and the *existing* entry whose name
 *     is that prefix keeps its size and bytes (the old code wrote over it);
 *   - a too-long path that would shorten to a *fresh* name creates nothing;
 *   - mkdir_path refuses an over-long tree and leaves its first component
 *     uncreated;
 *   - the refusals are the documented code (-5), not a generic -1.
 *
 * Build/run: scripts/vfs-longpath-selftest.sh */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "novusfs.h"
#include "vfs.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define CHAIN_COMPS 122u /* 122 x "/d" = 244 bytes of prefix */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static vfs_fs_t *view;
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

static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % SEC != 0) {
    bad_device_calls++;
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  if (first + span > BLOCKS) {
    bad_device_calls++;
    return 0;
  }
  return 1;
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

/* "/d" repeated `comps` times, no trailing slash. */
static void build_chain(char *dst, UINTN comps, const char *comp) {
  UINTN i, n = 0;

  for (i = 0; i < comps; i++) {
    const char *c = comp;
    dst[n++] = '/';
    while (*c != '\0') {
      dst[n++] = *c++;
    }
  }
  dst[n] = '\0';
}

static int read_matches(UINT32 ino, const char *want) {
  UINT8  buf[32];
  UINTN  len = strlen(want);

  memset(buf, 0, sizeof(buf));
  if (view->read(view, ino, 0, buf, len) != (INT64)len) {
    return 0;
  }
  return memcmp(buf, want, len) == 0;
}

static UINT64 size_of(UINT32 ino, int *ok) {
  UINT64 size = 0;
  UINT16 mode = 0;

  if (view->stat(view, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE) {
    *ok = 0;
    return 0;
  }
  *ok = 1;
  return size;
}

int main(void) {
  blkdev_t dev = {
    .name = "vfs-longpath", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  char   chain[VFS_PATH_MAX];
  /* Enough slack for every "%s..." build below to be provably in bounds: gcc
   * has to assume `chain` holds VFS_PATH_MAX - 1 characters, so
   * "%s/victim.tmp" is 255 + 11 = 266 bytes, "%sX" over `victim` 273, and so
   * on. One byte of slack raised -Werror=format-truncation on Linux (the
   * Windows build never sees it); 16 on the source and 32/64 on the derived
   * buffers leaves no room for argument. */
  char   victim[VFS_PATH_MAX + 16u];
  char   longer[VFS_PATH_MAX + 32u];
  char   fresh[VFS_PATH_MAX + 16u];
  char   toobig[VFS_PATH_MAX + 64u];
  UINT32 ino;
  int    ok = 0;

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

  /* A 244-byte directory chain: 122 levels of /d, each one a real inode. */
  build_chain(chain, CHAIN_COMPS, "d");
  CHECK(strlen(chain) == 244u);
  CHECK(vfs_mkdir_path(view, chain) == 0);
  {
    UINT32 cino = vfs_lookup_path(view, chain);

    CHECK(cino != 0u);
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "d", cino, "loop") != 0);
    CHECK(vfs_lookup_path(view, chain) == cino);
    CHECK(novusfs_dir_lookup(&fs, cino, "loop") == 0u);

  }

  /* The longest name the VFS can hold: 255 bytes. */
  snprintf(victim, sizeof(victim), "%s/victim.tmp", chain);
  CHECK(strlen(victim) == VFS_PATH_MAX - 1u);
  CHECK(vfs_write_file(view, victim, "OLD", 3) == 0);
  ino = vfs_lookup_path(view, victim);
  CHECK(ino != 0u);
  CHECK(size_of(ino, &ok) == 3u && ok);
  CHECK(read_matches(ino, "OLD"));

  CHECK(novusfs_link(&fs, ino, NOVUSFS_ROOT_INO, "alias") == 0);
  CHECK(novusfs_link(&fs, ino, NOVUSFS_ROOT_INO, "alias") != 0);
  CHECK(novusfs_link(&fs, NOVUSFS_ROOT_INO, NOVUSFS_ROOT_INO, "bad-link") != 0);
  CHECK(vfs_lookup_path(view, "/alias") == ino);
  CHECK(novusfs_link(&fs, ino, NOVUSFS_ROOT_INO, "second") == 0);
  CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "second", NOVUSFS_ROOT_INO, "alias") == 0);
  CHECK(vfs_lookup_path(view, "/second") == ino);
  CHECK(vfs_write_file(view, "/swap", "NEW", 3) == 0);
  CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "swap", NOVUSFS_ROOT_INO, "alias") == 0);
  CHECK(vfs_lookup_path(view, "/alias") != ino && read_matches(ino, "OLD"));
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "second") == 0);
  CHECK(vfs_lookup_path(view, victim) == ino && read_matches(ino, "OLD"));
  CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "alias") == 0);
  CHECK(novusfs_write(&fs, ino, NOVUSFS_FILE_MAX, "X", 1) == SVC_EFBIG);
  CHECK(novusfs_write(&fs, ino, ~(UINT64)0, "X", 1) == SVC_EFBIG);
  CHECK(read_matches(ino, "OLD"));

  /* One byte more: the old code shortened this to `victim` and wrote over
   * the 3-byte file. It must be refused, and the file must be intact. */
  snprintf(longer, sizeof(longer), "%sX", victim);
  CHECK(strlen(longer) == VFS_PATH_MAX);
  CHECK(vfs_write_file(view, longer, "NEW!!", 5) == -5);
  ino = vfs_lookup_path(view, victim);
  CHECK(ino != 0u);
  CHECK(size_of(ino, &ok) == 3u && ok);
  CHECK(read_matches(ino, "OLD"));

  /* The same overrun against a name that does not exist: the shortened
   * prefix is `.../fresh.binx`, and nothing may appear under it. */
  snprintf(fresh, sizeof(fresh), "%s/fresh.binx", chain);
  CHECK(strlen(fresh) == 255u);
  {
    /* 255 bytes still fits, so this ends up created and then removed. */
    CHECK(vfs_write_file(view, fresh, "F", 1) == 0);
    CHECK(vfs_lookup_path(view, fresh) != 0u);
    CHECK(vfs_unlink_path(view, fresh) == 0);

    /* 256 bytes: shortening would have produced `fresh` itself. */
    snprintf(toobig, sizeof(toobig), "%sY", fresh);
    CHECK(strlen(toobig) == 256u);
    CHECK(vfs_write_file(view, toobig, "Y", 1) == -5);
    CHECK(vfs_lookup_path(view, fresh) == 0u);
  }

  /* mkdir_path: a tree past the limit cannot be named afterwards, so it is
   * refused before the first component is created. */
  build_chain(toobig, 140, "q"); /* 280 bytes */
  CHECK(strlen(toobig) == 280u);
  CHECK(vfs_mkdir_path(view, toobig) == -5);
  CHECK(vfs_lookup_path(view, "/q") == 0u);

  /* A chain that fits still works, and so does the leaf: no over-correction. */
  CHECK(vfs_mkdir_path(view, chain) == 0);

  const char *names[] = {"/space name", "/*?", "/汉字", "/😀", "/Case", "/case"};
  UINT32 ids[sizeof(names) / sizeof(names[0])];
  for (UINT32 i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
    CHECK(vfs_write_file(view, names[i], "", 0) == 0);
    ids[i] = vfs_lookup_path(view, names[i]);
    CHECK(ids[i] != 0 && size_of(ids[i], &ok) == 0 && ok);
    for (UINT32 j = 0; j < i; j++) CHECK(ids[j] != ids[i]);
    CHECK(novusfs_creat(&fs, NOVUSFS_ROOT_INO, names[i] + 1) == 0);
    CHECK(novusfs_write(&fs, ids[i], 0, "X", 1) == 1);
    CHECK(read_matches(ids[i], "X"));
  }
  for (UINT32 i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
    CHECK(vfs_unlink_path(view, names[i]) == 0);
    CHECK(vfs_lookup_path(view, names[i]) == 0);
  }

  CHECK(vfs_mkdir_path(view, "/Novus/logs/boot") == 0);
  {
    UINT32 dir = vfs_lookup_path(view, "/Novus/logs/boot");
    UINT32 slot = novusfs_creat(&fs, dir, "kernel.0");
    CHECK(dir != 0u && slot != 0u);
    CHECK(view->lookup(view, dir, "kernel.0") == 0u);
    CHECK(view->creat(view, dir, "kernel.1") == 0u);
    CHECK(view->unlink(view, dir, "kernel.0") != 0);
    CHECK(view->rename(view, dir, "kernel.0", dir, "other") != 0);
    CHECK(view->link(view, ino, dir, "kernel.1") != 0);
    CHECK(novusfs_dir_lookup(&fs, dir, "kernel.0") == slot);
    CHECK(vfs_write_file(view, "/kernel.0", "X", 1) == 0);
  }

  /* No handles are open: dropping the last name must free the underlying
   * inode and data block, not merely hide both names from lookup. */
  {
    novusfs_inode_t record = {0};
    UINT64 free_before = 0, free_after = 0;

    CHECK(novusfs_inode_read(&fs, ino, &record) == 0);
    CHECK(record.mode == NOVUSFS_IFILE && record.nlinks == 1u && record.blocks == 1u);
    CHECK(novusfs_balloc_free_count_checked(&fs, &free_before) == 0);
    CHECK(vfs_unlink_path(view, victim) == 0);
    CHECK(vfs_lookup_path(view, victim) == 0u);
    CHECK(novusfs_inode_read(&fs, ino, &record) == 0);
    CHECK(record.mode == NOVUSFS_IFREE && record.nlinks == 0u && record.blocks == 0u);
    CHECK(novusfs_balloc_free_count_checked(&fs, &free_after) == 0);
    CHECK(free_after == free_before + 1u);
    CHECK(novusfs_creat(&fs, NOVUSFS_ROOT_INO, "reused-inode") == ino);
  }

  CHECK(bad_device_calls == 0u);
  fprintf(stderr, "[VFSLONGPATH-TEST] %u checks, %u failures\n", checks,
          failures);
  return failures == 0u ? 0 : 1;
}
