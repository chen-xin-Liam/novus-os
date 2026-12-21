/* Host-side check for rewriting a file on a FAT32 volume.
 *
 * `fat_write_file()` is the only writer the kernel has for a FAT volume (the
 * crash-dump / ESP path). It used to release the file's old cluster chain
 * BEFORE it allocated and filled the new one, so every rewrite that then
 * failed - a volume with no room for the bigger image, or one device write
 * that answered -1 - left the directory entry naming clusters that were
 * already back on the free list. The bytes were gone, and the next allocation
 * handed those clusters to another file: silent cross-linking, on a
 * filesystem Windows also writes.
 *
 * The same walk leaked space: a cluster allocated by a write that failed a
 * moment later stayed marked in use with nothing pointing at it.
 *
 * This test drives the real `fs/fat/fat.c` against a synthetic FAT32 volume
 * whose free space can be squeezed exactly, and asserts the contract a caller
 * depends on:
 *   - a rewrite that cannot be completed returns -1 and leaves the file
 *     readable with its previous bytes and its previous size;
 *   - the free-cluster count is unchanged after such a failure (no leak, and
 *     no cluster handed back while the entry still names it);
 *   - a rewrite that does fit replaces the bytes and the size, and releases
 *     exactly the old chain.
 *
 * Build/run: scripts/fat-write-selftest.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat.h"

#define SECTOR 512u
#define TOTAL_SECTORS 700000u
#define RESERVED 32u
#define FAT_SECTORS 700u
#define SPC 8u
/* Clusters the fake medium actually stores (8 MiB). Anything past this is
 * reported as "not written" so a test that wanders out of the mapped window
 * says so instead of passing on zeroes. */
#define MAPPED_CLUSTERS 2048u

static UINT8  bpb[SECTOR];
static UINT8 *fatbuf;     /* FAT_SECTORS * SECTOR bytes == the whole table */
static UINT8 *mapbuf;     /* MAPPED_CLUSTERS * SPC * SECTOR bytes */
static UINT32 data_start;
static UINT32 clusters;
static UINT32 out_of_map_writes;
static int    fail_data_writes;  /* 1: any write inside the data area fails */
static UINT32 checks, failures;
static fat_fs_t fs;
/* fat_mount() keeps the pointer, so the device must outlive the call. */
static blkdev_t dev;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

static void put16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
}

static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static UINT32 get32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

/* ---- the fake medium ------------------------------------------------- */

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT8 *out = (UINT8 *)buf;
  UINTN  i;

  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  for (i = 0; i < count; i++, sector++) {
    if (sector == 0u) {
      memcpy(out + i * SECTOR, bpb, SECTOR);
    } else if (sector >= RESERVED && sector < RESERVED + FAT_SECTORS) {
      memcpy(out + i * SECTOR, fatbuf + (sector - RESERVED) * SECTOR, SECTOR);
    } else if (sector >= data_start &&
               sector - data_start < (UINT64)MAPPED_CLUSTERS * SPC) {
      memcpy(out + i * SECTOR, mapbuf + (sector - data_start) * SECTOR, SECTOR);
    } else {
      memset(out + i * SECTOR, 0xCC, SECTOR); /* unmapped: never written */
    }
  }
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  const UINT8 *in = (const UINT8 *)buf;
  UINTN i;

  (void)d;
  if (count == 0u || sector + count > TOTAL_SECTORS) {
    return -1;
  }
  if (sector >= data_start && fail_data_writes) {
    return -1; /* the device answers -1 after the log/allocation writes */
  }
  for (i = 0; i < count; i++, sector++) {
    if (sector == 0u) {
      memcpy(bpb, in + i * SECTOR, SECTOR);
    } else if (sector >= RESERVED && sector < RESERVED + FAT_SECTORS) {
      memcpy(fatbuf + (sector - RESERVED) * SECTOR, in + i * SECTOR, SECTOR);
    } else if (sector >= data_start &&
               sector - data_start < (UINT64)MAPPED_CLUSTERS * SPC) {
      memcpy(mapbuf + (sector - data_start) * SECTOR, in + i * SECTOR, SECTOR);
    } else {
      out_of_map_writes++;
    }
  }
  return 0;
}

/* ---- volume construction --------------------------------------------- */

static UINT32 fat_get(UINT32 clus) { return get32(fatbuf + clus * 4u); }

static void fat_set(UINT32 clus, UINT32 value) {
  put32(fatbuf + clus * 4u, value & 0x0FFFFFFFu);
}

static int mount_volume(void) {

  memset(bpb, 0, sizeof(bpb));
  bpb[0] = 0xEB;
  bpb[1] = 0x3C;
  bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  put16(bpb + 11, SECTOR);
  bpb[13] = (UINT8)SPC;
  put16(bpb + 14, RESERVED);
  bpb[16] = 1;
  put16(bpb + 17, 0);
  put16(bpb + 19, 0);
  put32(bpb + 32, TOTAL_SECTORS);
  bpb[21] = 0xF8;
  put16(bpb + 22, 0);
  put32(bpb + 36, FAT_SECTORS);
  put32(bpb + 44, 2u); /* root cluster */
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  free(fatbuf);
  fatbuf = (UINT8 *)calloc((size_t)FAT_SECTORS * SECTOR, 1);
  free(mapbuf);
  mapbuf = (UINT8 *)calloc((size_t)MAPPED_CLUSTERS * SPC * SECTOR, 1);
  if (fatbuf == NULL || mapbuf == NULL) {
    return -1;
  }
  data_start = RESERVED + FAT_SECTORS;
  clusters = (TOTAL_SECTORS - data_start) / SPC;
  fat_set(0, 0x0FFFFFF8u);
  fat_set(1, 0x0FFFFFFFu);
  fat_set(2, 0x0FFFFFFFu); /* root directory owns cluster 2 */

  memset(&dev, 0, sizeof(dev));
  dev.name = "fat-write-selftest";
  dev.sector_count = TOTAL_SECTORS;
  dev.block_size = SECTOR;
  memset(&fs, 0, sizeof(fs));
  return fat_mount(&fs, &dev);
}

/* Mark every cluster used except the ones in `keep` (and never 0/1). */
static void fill_volume(const UINT32 *keep, UINT32 nkeep) {
  UINT32 c;

  for (c = 2u; c < clusters + 2u; c++) {
    UINT32 k;
    int    held = 0;

    for (k = 0; k < nkeep; k++) {
      if (keep[k] == c) {
        held = 1;
        break;
      }
    }
    if (held) {
      continue;
    }
    if (fat_get(c) == 0u) {
      fat_set(c, 0x0FFFFFFFu);
    }
  }
}

static void release_clusters(UINT32 from, UINT32 count) {
  UINT32 i;

  for (i = 0; i < count; i++) {
    fat_set(from + i, 0u);
  }
}

/* Free space reported by the driver, in clusters. */
static UINT32 free_clusters(void) {
  UINT64 total = 0, freeb = 0;

  if (fat_statfs(&fs, &total, &freeb, NULL) != 0) {
    return 0xFFFFFFFFu;
  }
  return (UINT32)(freeb / (SPC * SECTOR));
}

/* Walk the chain of `ino` and return how many clusters it holds. */
static UINT32 chain_len(UINT32 first) {
  UINT32 n = 0;
  UINT32 c = first;

  while (c >= 2u && c < clusters + 2u && n <= clusters) {
    n++;
    c = fat_get(c) & 0x0FFFFFFFu;
    if (c >= 0x0FFFFFF8u) {
      break;
    }
  }
  return n;
}

/* ---- the checks ------------------------------------------------------ */

#define A_BYTES (3u * SPC * SECTOR)   /* exactly three clusters */

static UINT8 pattern[8u * SPC * SECTOR];
static UINT8 readback[8u * SPC * SECTOR];

static void fill_pattern(UINT8 *buf, UINT32 len, UINT8 seed) {
  UINT32 i;

  for (i = 0; i < len; i++) {
    buf[i] = (UINT8)(seed + i * 7u);
  }
}

/* The directory node caches what it read on the first walk, so a check that
 * must see the medium after a write drops that cache first. */
static UINT32 lookup_fresh(const char *name) {
  fs.nodes[FAT_ROOT_INO].scanned = 0u;
  fs.used_nodes = 2u;
  fs.cur_ino = 0u;
  return fat_lookup(&fs, FAT_ROOT_INO, name);
}

/* Read `len` bytes of `name` back through the driver and compare. */
static int read_matches(const char *name, const UINT8 *want, UINT32 len,
                        UINT32 *out_size, UINT32 *out_chain) {
  UINT32 ino = lookup_fresh(name);
  UINT64 size = 0;
  INT64  got;

  if (ino == 0u || fat_stat(&fs, ino, &size, NULL) != 0) {
    return 0;
  }
  memset(readback, 0, sizeof(readback));
  got = fat_read(&fs, ino, 0, readback, len);
  if (out_size != NULL) {
    *out_size = (UINT32)size;
  }
  if (out_chain != NULL) {
    *out_chain = fs.nodes[ino].first_cluster;
  }
  return got == (INT64)len && size == (UINT64)len &&
         memcmp(readback, want, len) == 0;
}

int main(void) {
  UINT32 free0, free_after, size = 0, chain = 0, ino;
  const UINT32 keep_none[1] = { 0u };
  vfs_fs_t view;

  CHECK(mount_volume() == 0);
  CHECK(fs.fat_type == 32u);
  CHECK(clusters > 65525u);
  /* ---- 1. a new file lands on the medium and reads back --------------- */
  fill_pattern(pattern, A_BYTES, 0x11u);
  free0 = free_clusters();
  CHECK(free0 != 0xFFFFFFFFu);
  CHECK(fat_write_file(&fs, "A.TXT", pattern, A_BYTES) == 0);
  CHECK(read_matches("A.TXT", pattern, A_BYTES, &size, &chain) != 0);
  CHECK(size == A_BYTES);
  CHECK(chain_len(chain) == 3u);
  free_after = free_clusters();
  CHECK(free_after == free0 - 3u);

  /* The VFS adapter reads the same bytes. */
  memset(&view, 0, sizeof(view));
  fat_vfs_init(&view, &fs);
  ino = lookup_fresh("A.TXT");
  CHECK(ino != 0u);
  CHECK(view.read != NULL);
  memset(readback, 0, sizeof(readback));
  CHECK(view.read != NULL && view.read(&view, ino, 0, readback, A_BYTES) ==
                                 (INT64)A_BYTES);
  CHECK(memcmp(readback, pattern, A_BYTES) == 0);

  /* ---- 2. a rewrite with no room at all must not touch the file ------- */
  fill_volume(keep_none, 0u);
  CHECK(free_clusters() == 0u);
  CHECK(fat_write_file(&fs, "A.TXT", pattern, 4u * SPC * SECTOR) == -1);
  CHECK(free_clusters() == 0u); /* nothing allocated, nothing released */
  fill_pattern(pattern, A_BYTES, 0x11u);
  CHECK(read_matches("A.TXT", pattern, A_BYTES, &size, &chain) != 0);
  CHECK(size == A_BYTES);
  CHECK(chain_len(chain) == 3u);

  /* ---- 3. a rewrite that runs out of room halfway must not leak -------- */
  /* Four free clusters, five needed: the first four are allocated and then
   * given back when the fifth cannot be had. */
  release_clusters(8u, 4u);
  CHECK(free_clusters() == 4u);
  CHECK(fat_write_file(&fs, "A.TXT", pattern, 5u * SPC * SECTOR) == -1);
  CHECK(free_clusters() == 4u);
  fill_pattern(pattern, A_BYTES, 0x11u);
  CHECK(read_matches("A.TXT", pattern, A_BYTES, &size, &chain) != 0);
  CHECK(size == A_BYTES);
  CHECK(chain_len(chain) == 3u);

  /* ---- 4. a device that answers -1 mid-write keeps the old bytes ------ */
  {
    UINT8  big[5u * SPC * SECTOR];
    UINT32 big_size = sizeof(big);
    UINT32 free_before, free_after_write;

    release_clusters(16u, 8u); /* 4 already free from step 3, 8 more */
    free_before = free_clusters();
    CHECK(free_before == 12u);
    /* 5 clusters for the new image, 3 released with the old chain. */
    CHECK(fat_write_file(&fs, "A.TXT", pattern, big_size) == 0);
    free_after_write = free_clusters();
    CHECK(free_after_write == free_before - 2u);
    CHECK(read_matches("A.TXT", pattern, big_size, &size, &chain) != 0);
    CHECK(size == big_size);
    CHECK(chain_len(chain) == 5u);

    fill_pattern(big, big_size, 0x77u);
    fail_data_writes = 1;
    CHECK(fat_write_file(&fs, "A.TXT", big, big_size) == -1);
    fail_data_writes = 0;
    CHECK(free_clusters() == free_after_write); /* allocation rolled back */
    CHECK(read_matches("A.TXT", pattern, big_size, &size, &chain) != 0);
    CHECK(size == big_size);
    CHECK(chain_len(chain) == 5u);

    /* The failure has to leave A.TXT readable after the next file takes the
     * space - that is the whole point. A driver that released A's chain
     * before it knew the new image fit lets the next allocation hand those
     * clusters out again, and the file the caller was told "still holds its
     * bytes" is now someone else's data. */
    fill_pattern(big, big_size, 0xC3u);
    CHECK(fat_write_file(&fs, "C.TXT", big, big_size) == 0);
    CHECK(read_matches("A.TXT", pattern, big_size, &size, &chain) != 0);
    CHECK(size == big_size);
    CHECK(chain_len(chain) == 5u);
  }

  /* ---- 5. a rewrite that fits replaces the bytes and the size ---------- */
  {
    UINT8  small[2u * SPC * SECTOR];
    UINT32 free_before = free_clusters();

    fill_pattern(small, sizeof(small), 0x99u);
    CHECK(fat_write_file(&fs, "A.TXT", small, sizeof(small)) == 0);
    /* Two clusters for the new image, the old five released. */
    CHECK(free_clusters() == free_before + 3u);
    CHECK(read_matches("A.TXT", small, sizeof(small), &size, &chain) != 0);
    CHECK(size == sizeof(small));
    CHECK(chain_len(chain) == 2u);
  }

  /* ---- 6. an empty file is legal and takes no cluster ------------------ */
  {
    UINT32 free_before = free_clusters();
    UINT64 fsize = 1u;

    CHECK(fat_write_file(&fs, "B.TXT", pattern, 0u) == 0);
    CHECK(free_clusters() == free_before);
    ino = lookup_fresh("B.TXT");
    CHECK(ino != 0u);
    CHECK(fat_stat(&fs, ino, &fsize, NULL) == 0 && fsize == 0u);
  }

  CHECK(out_of_map_writes == 0u);

  free(fatbuf);
  free(mapbuf);
  if (failures != 0) {
    fprintf(stderr, "[FAT-WRITE] %u checks, %u failures\n", checks, failures);
    return 1;
  }
  printf("[FAT-WRITE] %u checks, 0 failures\n", checks);
  return 0;
}
