/* Host-side check for names longer than a NovusFS directory entry can hold.
 *
 * NAME_MAX is 56 bytes and novusfs_dir_add() refuses anything longer, so a
 * component of 57 bytes cannot exist on the volume at all. Two walkers above
 * that layer used to copy the component into a 57-byte buffer and stop when it
 * was full, then compare the *prefix* against the directory:
 *
 *   novusfs_mkdir_p("/<57 a's>")     created "/<56 a's>" and reported the new
 *                                   directory's inode: a seed or an installer
 *                                   step succeeded under a name it never asked
 *                                   for, and looking the real name up again
 *                                   finds nothing.
 *   novusfs_lookup_path("/<57 a's>") resolved the inode of "/<56 a's>": the
 *                                   caller got a different file than the one in
 *                                   its own path, with no error to notice.
 *
 * Both now refuse the component. The checks below pin the boundary (56 works,
 * 57 is refused), pin that a refusal leaves the volume untouched, and pin that
 * the 57-byte name never answers for the 56-byte file that is really there.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u                         /* 4 MiB */
#define NAME_MAX_B NOVUSFS_NAME_MAX          /* 56 */
#define IMG_BYTES (BLOCKS * NOVUSFS_BLOCK_SIZE)

static UINT8 *medium;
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

static int in_range(UINT64 off, UINT64 len) {
  return off + len <= IMG_BYTES && (off % BLKDEV_SECTOR_SIZE) == 0 &&
         (len % BLKDEV_SECTOR_SIZE) == 0 && len != 0;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(buf, medium + off, (size_t)len);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 off = sector * BLKDEV_SECTOR_SIZE;
  UINT64 len = (UINT64)count * BLKDEV_SECTOR_SIZE;

  (void)d;
  if (!in_range(off, len)) {
    return -1;
  }
  memcpy(medium + off, buf, (size_t)len);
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

/* "a" repeated `n` times, NUL terminated; `n` may reach sizeof(buf) - 1. */
static void rep(char *buf, UINTN size, char c, UINTN n) {
  UINTN i;

  for (i = 0; i < n && i + 1u < size; i++) {
    buf[i] = c;
  }
  buf[i] = '\0';
}

int main(void) {
  blkdev_t dev = {
    .name = "namelen",
    .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  char name57[NAME_MAX_B + 2u];
  char name56[NAME_MAX_B + 2u];
  char path[NAME_MAX_B * 3u];
  char leaf[64];
  UINT64 free0, free1;
  UINT32 ino;
  UINT32 a56, a57;
  UINT8 payload[32];

  medium = (UINT8 *)malloc(IMG_BYTES);
  if (medium == NULL) {
    fprintf(stderr, "out of memory\n");
    return 1;
  }
  memset(medium, 0, IMG_BYTES);
  memset(payload, 0x5A, sizeof(payload));

  rep(name56, sizeof(name56), 'a', NAME_MAX_B);
  rep(name57, sizeof(name57), 'a', NAME_MAX_B + 1u);
  CHECK(strlen(name56) == NAME_MAX_B);
  CHECK(strlen(name57) == NAME_MAX_B + 1u);

  CHECK(novusfs_format(&fs, &dev) == 0);
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);

  /* 1. The longest storable component is still storable: the refusal below is
   *    a boundary, not a blanket shortening of the usable name length. */
  snprintf(path, sizeof(path), "/%s", name56);
  a56 = novusfs_mkdir_p(&fs, path);
  CHECK(a56 != 0);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, path) == a56);
  free1 = novusfs_balloc_free_count(&fs);
  CHECK(free1 == free0 - 1u); /* one directory block */

  /* 2. 57 bytes is refused by both walkers, and the refusal leaves no
   *    directory behind - not the real name (it cannot exist) and not the
   *    prefix. The lookup comes first so that it is pinned against the
   *    directory created above, not against whatever mkdir_p would make. */
  snprintf(path, sizeof(path), "/%s", name57);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, path) == 0);
  CHECK(novusfs_mkdir_p(&fs, path) == 0);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, path) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free1);

  /* 3. The same inside an existing tree: "/ok/<57>/sub" must not create
   *    "/ok/<56>/sub". */
  CHECK(novusfs_mkdir_p(&fs, "/ok") != 0);
  snprintf(path, sizeof(path), "/ok/%s/sub", name57);
  CHECK(novusfs_mkdir_p(&fs, path) == 0);
  snprintf(path, sizeof(path), "/ok/%s", name56);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, path) == 0);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, "/ok/sub") == 0);

  /* 4. A file that really carries the 56-byte name must not answer to the
   *    57-byte one: the old walk truncated and returned this inode. */
  ino = novusfs_creat(&fs, a56, "b.bin");
  CHECK(ino != 0);
  CHECK(novusfs_write(&fs, ino, 0, payload, sizeof(payload)) ==
        (INT64)sizeof(payload));
  snprintf(leaf, sizeof(leaf), "%s", name56);
  a57 = 0;
  {
    char dir_path[NAME_MAX_B + 4u];
    char long_leaf[NAME_MAX_B + 2u];

    snprintf(dir_path, sizeof(dir_path), "/%s", name56);
    snprintf(long_leaf, sizeof(long_leaf), "%s%c", name56, 'a');
    snprintf(path, sizeof(path), "%s/%s", dir_path, long_leaf);
    a57 = novusfs_lookup_path(&fs, fs.sb.root_inode, path);
    CHECK(a57 == 0); /* old code returned the directory itself */
    /* The 56-byte directory is still reachable under its own name, and the
     * file created inside it is still there. */
    CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, dir_path) == a56);
    snprintf(path, sizeof(path), "%s/b.bin", dir_path);
    ino = novusfs_lookup_path(&fs, fs.sb.root_inode, path);
    CHECK(ino != 0);
  }

  /* 5. Directory creation with the too-long leaf is refused by the backend
   *    too, and a refused create does not consume a block. */
  free1 = novusfs_balloc_free_count(&fs);
  CHECK(novusfs_mkdir(&fs, a56, name57) == 0);
  CHECK(novusfs_creat(&fs, a56, name57) == 0);
  CHECK(novusfs_balloc_free_count(&fs) == free1);

  /* 6. Ordinary names and lookups are untouched. */
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, "/ok") != 0);
  CHECK(novusfs_lookup_path(&fs, fs.sb.root_inode, "/") ==
        fs.sb.root_inode);

  novusfs_unmount(&fs);
  free(medium);
  printf("[NAMELEN-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
