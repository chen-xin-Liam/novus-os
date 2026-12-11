/* Host-side check for directories that outgrow one block.
 *
 * NovusFS keeps a directory as a flat array of 64-byte records and resolves
 * slot n through novusfs_inode_bmap(), so a directory with more than 64
 * entries crosses the direct-to-indirect boundary and every later lookup,
 * readdir and removal walks a second pointer level.  Nothing in the suite
 * exercised that: the other scripts stop at a handful of names, all of them
 * short.  This run builds a 202-entry directory (199 files plus "." and
 * ".."), checks it before and after a remount, deletes half of it, re-adds
 * entries that must reuse the freed slots without growing the directory, and
 * finishes with the NAME_MAX boundary.  After every step the free-block count
 * has to match the blocks the layout actually implies, so a slot or an inode
 * that quietly leaks shows up as a number, not as "looks fine".
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 1024u /* 4 MiB */
#define NFILES 200
#define NEWFILES 100
#define DIR_BLOCKS 4u /* (NFILES + 2) * 64 B = 12,928 B -> 4 blocks */

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;
static UINT32 listed;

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

/* Content of file n: every byte carries the file index, so a wrong inode
 * cannot pass by reading plausible data. */
static UINT8 pat(UINT32 n) { return (UINT8)(0x40u + (n % 0x3Fu)); }

/* "f012" followed by 'x' up to `want` characters. Every fifth name is 52
 * characters long, which is four below NOVUSFS_NAME_MAX (56): long enough
 * to make the record look different, short enough to be legal. */
static void name_of(char *dst, char tag, int n, int want) {
  int len = 0;

  dst[len++] = tag;
  dst[len++] = (char)('0' + (n / 100) % 10);
  dst[len++] = (char)('0' + (n / 10) % 10);
  dst[len++] = (char)('0' + n % 10);
  while (len < want) {
    dst[len++] = 'x';
  }
  dst[len] = 0;
}

static const char *slash_d(char *dst, const char *name) {
  int i = 0;

  dst[0] = '/';
  dst[1] = 'd';
  dst[2] = '/';
  while (name[i] != 0) {
    dst[3 + i] = name[i];
    i++;
  }
  dst[3 + i] = 0;
  return dst;
}

static void count_cb(void *ctx, UINT32 ino, const char *name) {
  (void)ctx;
  (void)ino;
  (void)name;
  listed++;
}

static UINT32 dir_ino(void) {
  return novusfs_lookup_path(&fs, fs.sb.root_inode, "/d");
}

int main(void) {
  blkdev_t dev = {
    .name = "dirscale",
    .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  char name[256], path[300];
  UINT8 blk[NOVUSFS_BLOCK_SIZE];
  UINT32 d, ino;
  UINT64 free0, free1;
  int i, bad;

  CHECK(novusfs_format(&fs, &dev) == 0);
  /* format() leaves the volume mounted; a second mount is refused. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 != 0u);
  d = novusfs_mkdir(&fs, fs.sb.root_inode, "d");
  CHECK(d != 0);
  CHECK(free0 - novusfs_balloc_free_count(&fs) == 1u); /* one dir block */

  /* 200 files: the directory now needs four data blocks. */
  for (i = 0; i < NFILES; i++) {
    name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
    ino = novusfs_creat(&fs, d, name);
    if (ino == 0) {
      fprintf(stderr, "creat f%d failed\n", i);
      failures++;
      break;
    }
    memset(blk, pat((UINT32)i), sizeof(blk));
    if (novusfs_write(&fs, ino, 0, blk, sizeof(blk)) != (INT64)sizeof(blk)) {
      fprintf(stderr, "write f%d failed\n", i);
      failures++;
      break;
    }
  }
  CHECK(free0 - novusfs_balloc_free_count(&fs) == NFILES + DIR_BLOCKS);

  listed = 0;
  CHECK(novusfs_dir_readdir(&fs, d, count_cb, NULL) == 0);
  CHECK(listed == NFILES + 2u);

  bad = 0;
  for (i = 0; i < NFILES; i++) {
    name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
    if (novusfs_lookup_path(&fs, fs.sb.root_inode, slash_d(path, name)) == 0) {
      bad++;
    }
  }
  CHECK(bad == 0);

  /* Remount: the indirect part of the directory has to come back too. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(dir_ino() != 0);
  bad = 0;
  for (i = 0; i < NFILES; i++) {
    name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
    ino = novusfs_lookup_path(&fs, fs.sb.root_inode, slash_d(path, name));
    if (ino == 0) {
      bad++;
      continue;
    }
    memset(blk, 0, sizeof(blk));
    if (novusfs_read(&fs, ino, 0, blk, sizeof(blk)) != (INT64)sizeof(blk) ||
        blk[0] != pat((UINT32)i) || blk[NOVUSFS_BLOCK_SIZE - 1u] != pat((UINT32)i)) {
      bad++;
    }
  }
  CHECK(bad == 0);
  listed = 0;
  CHECK(novusfs_dir_readdir(&fs, dir_ino(), count_cb, NULL) == 0);
  CHECK(listed == NFILES + 2u);

  /* Delete every second file: the entries free their data blocks and leave
   * holes a later add has to reuse instead of growing the directory. */
  bad = 0;
  for (i = 0; i < NFILES; i += 2) {
    name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
    if (novusfs_unlink(&fs, dir_ino(), name) != 0) {
      bad++;
    }
  }
  CHECK(bad == 0);

  d = dir_ino();
  CHECK(d != 0);
  for (i = 0; i < NEWFILES; i++) {
    name_of(name, 'g', i, (i % 3 == 0) ? 50 : 0);
    ino = novusfs_creat(&fs, d, name);
    if (ino == 0) {
      fprintf(stderr, "creat g%d failed\n", i);
      failures++;
      break;
    }
    memset(blk, pat((UINT32)(0x80u + i)), sizeof(blk));
    if (novusfs_write(&fs, ino, 0, blk, sizeof(blk)) != (INT64)sizeof(blk)) {
      fprintf(stderr, "write g%d failed\n", i);
      failures++;
      break;
    }
  }
  /* No fifth directory block: the 100 new names fitted into the holes. */
  free1 = novusfs_balloc_free_count(&fs);
  /* Half of the f's were deleted, so the live set is NFILES/2 f's plus
   * NEWFILES g's, each one data block, plus the four directory blocks. */
  CHECK(free0 - free1 == (NFILES / 2 + NEWFILES + DIR_BLOCKS));

  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(dir_ino() != 0);
  {
    int ghosts = 0, missing = 0, gbad = 0;

    for (i = 0; i < NFILES; i++) {
      name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
      ino = novusfs_lookup_path(&fs, fs.sb.root_inode, slash_d(path, name));
      if (i % 2 == 0) {
        if (ino != 0) {
          ghosts++;
        }
      } else if (ino == 0) {
        missing++;
      }
    }
    for (i = 0; i < NEWFILES; i++) {
      name_of(name, 'g', i, (i % 3 == 0) ? 50 : 0);
      ino = novusfs_lookup_path(&fs, fs.sb.root_inode, slash_d(path, name));
      if (ino == 0) {
        missing++;
        continue;
      }
      memset(blk, 0, sizeof(blk));
      if (novusfs_read(&fs, ino, 0, blk, sizeof(blk)) != (INT64)sizeof(blk) ||
          blk[0] != pat((UINT32)(0x80u + i))) {
        gbad++;
      }
    }
    CHECK(ghosts == 0);
    CHECK(missing == 0);
    CHECK(gbad == 0);
    listed = 0;
    CHECK(novusfs_dir_readdir(&fs, dir_ino(), count_cb, NULL) == 0);
    CHECK(listed == NFILES / 2 + NEWFILES + 2u);
  }

  /* Name length boundary: NAME_MAX is accepted, NAME_MAX + 1 is not. */
  {
    char big[NOVUSFS_NAME_MAX + 8];
    int k;

    for (k = 0; k < (int)NOVUSFS_NAME_MAX; k++) {
      big[k] = (char)('a' + (k % 26));
    }
    big[k] = 0;
    ino = novusfs_creat(&fs, dir_ino(), big);
    CHECK(ino != 0);
    CHECK(novusfs_dir_lookup(&fs, dir_ino(), big) == ino);
    CHECK(novusfs_unlink(&fs, dir_ino(), big) == 0);
    big[k] = 'z';
    big[k + 1] = 0;
    CHECK(novusfs_creat(&fs, dir_ino(), big) == 0);
  }

  /* Empty the directory: every data block it named has to come back.  The
   * directory keeps its own four blocks because removal leaves the holes in
   * place. */
  {
    int unlink_fail = 0;

    for (i = 1; i < NFILES; i += 2) {
      name_of(name, 'f', i, (i % 5 == 0) ? 52 : 0);
      if (novusfs_unlink(&fs, dir_ino(), name) != 0) {
        unlink_fail++;
      }
    }
    for (i = 0; i < NEWFILES; i++) {
      name_of(name, 'g', i, (i % 3 == 0) ? 50 : 0);
      if (novusfs_unlink(&fs, dir_ino(), name) != 0) {
        unlink_fail++;
      }
    }
    CHECK(unlink_fail == 0);
    CHECK(novusfs_balloc_free_count(&fs) == free0 - DIR_BLOCKS);
    listed = 0;
    CHECK(novusfs_dir_readdir(&fs, dir_ino(), count_cb, NULL) == 0);
    CHECK(listed == 2u);
  }

  free1 = novusfs_balloc_free_count(&fs);
  novusfs_unmount(&fs);
  printf("[DIRSCALE-TEST] %u checks, %u failures, free=%llu/%llu\n", checks,
         failures, (unsigned long long)free1, (unsigned long long)free0);
  return failures == 0 ? 0 : 1;
}
