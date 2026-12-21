/**
 * Novus OS - ext4 unwritten (preallocated) extend self test (host).
 *
 * An extent whose ee_len carries bit 15 is "unwritten": the blocks belong to
 * the file, but nothing has been written to them, and every ext4 reader is
 * required to see zeros there. The driver masked the bit off and mapped the
 * blocks as ordinary data, so a read handed back whatever the medium still
 * held - a freed file's contents, the previous owner of a resized block, or
 * another file's data. Nothing logged, nothing failed: the file simply read
 * as bytes it never contained.
 *
 * This test runs the real fs/ext4/inode.c against a RAM disk and checks, from
 * the outside:
 *   1. a read of an unwritten run returns zeros, byte for byte, including a
 *      read that starts in initialised data and crosses into the run;
 *   2. the blocks on the medium are untouched by that read (the driver must
 *      not "repair" the file by zeroing the medium);
 *   3. ext4_map_block() still answers with the physical block of an unwritten
 *      run (directory walks and the rollback collector rely on it);
 *   4. a write that starts in an unwritten run is refused, with the reason on
 *      the log, and leaves both the medium and the inode untouched;
 *   5. a write into initialised data still works, so the refusal is not a
 *      blanket "no writes to extent files";
 *   6. a write that crosses from initialised into unwritten data lands what it
 *      can and stops at the run (partial count, run untouched).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "ext4.h"
#include "ext4_int.h"

#define BLOCKS 256u
#define BS     EXT4_BLOCK_MAX
#define INO    1u
#define INO_BLK 10u

static UINT8 medium[BLOCKS][EXT4_BLOCK_MAX];
static ext4_fs_t fs;
static UINT32 checks, failures;
static UINT32 allocs, frees;

static char   g_log[4096];
static UINT32 g_log_n;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) {
  if (s == NULL) {
    return;
  }
  while (*s != '\0' && g_log_n + 1u < sizeof(g_log)) {
    g_log[g_log_n++] = *s++;
  }
  g_log[g_log_n] = '\0';
}

void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }

static int log_has(const char *needle) {
  return strstr(g_log, needle) != NULL;
}

int ext4_blk_read(ext4_fs_t *f, UINT64 blk, void *buf) {
  if (blk >= BLOCKS) {
    return -1;
  }
  memcpy(buf, medium[blk], f->block_size);
  return 0;
}

int ext4_blk_write(ext4_fs_t *f, UINT64 blk, const void *buf) {
  if (blk >= BLOCKS) {
    return -1;
  }
  memcpy(medium[blk], buf, f->block_size);
  return 0;
}

int ext4_alloc_block(ext4_fs_t *f, UINT64 *out) {
  (void)f;
  (void)out;
  allocs++;
  return -1; /* nothing in this test may allocate */
}

int ext4_free_block(ext4_fs_t *f, UINT64 blk) {
  (void)f;
  (void)blk;
  frees++;
  return 0;
}

UINT64 ext4_inode_block(const ext4_fs_t *f, UINT32 ino) {
  (void)f;
  (void)ino;
  return INO_BLK;
}

static void wr16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void wr32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void put_extent(UINT8 *node, UINT32 i, UINT32 lblk, UINT32 raw_len,
                       UINT64 phys) {
  UINT8 *e = node + 12u + i * 12u;

  wr32(e + 0, lblk);
  wr16(e + 4, (UINT16)raw_len);
  wr16(e + 6, (UINT16)(phys >> 32));
  wr32(e + 8, (UINT32)(phys & 0xFFFFFFFFu));
}

static void all_bytes(UINT8 *p, UINT32 n, UINT8 v) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    p[i] = v;
  }
}

static int all_are(const UINT8 *p, UINT32 n, UINT8 v) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    if (p[i] != v) {
      return 0;
    }
  }
  return 1;
}

/* Build the inode record of INO on the medium: three runs. */
static void build_inode(void) {
  UINT8 *p = medium[INO_BLK];
  UINT8 *root;

  memset(p, 0, BS);
  wr16(p + 0x00, 0x8180u);           /* S_IFREG | 0644 */
  wr32(p + 0x04, 6u * BS);           /* i_size */
  wr16(p + 0x1A, 1u);                /* i_links_count */
  wr32(p + 0x1C, 6u * (BS / 512u));  /* i_blocks */
  wr32(p + 0x20, 0u);                /* i_flags: extents by magic */
  root = p + 0x28;
  wr16(root + 0, EXT4_EXTENT_MAGIC);
  wr16(root + 2, 3u);
  wr16(root + 4, 4u);
  wr16(root + 6, 0u);
  wr32(root + 8, 11u);               /* i_generation */
  /* blocks 0-1 initialised, blocks 2-4 unwritten, block 5 initialised */
  put_extent(root, 0, 0u, 2u, 30u);
  put_extent(root, 1, 2u, 3u | 0x8000u, 40u);
  put_extent(root, 2, 5u, 1u, 50u);
}

int main(void) {
  UINT8  inode_snapshot[BS];
  UINT8  rd[6u * BS];
  UINT8  payload[32];
  UINT32 i;
  INT64  rc;

  memset(&fs, 0, sizeof(fs));
  memset(medium, 0, sizeof(medium));
  fs.block_size = BS;
  fs.block_shift = 12u;
  fs.inodes_per_group = 16u;
  fs.inode_size = 256u;
  fs.blocks_count = BLOCKS;
  fs.read_only = 0u;

  build_inode();
  /* Contents on the medium. The unwritten run holds 0xBB: stale data from
   * whatever owned those blocks before the file reserved them. */
  all_bytes(medium[30], BS, 0xAA);
  all_bytes(medium[31], BS, 0xAA);
  all_bytes(medium[40], BS, 0xBB);
  all_bytes(medium[41], BS, 0xBB);
  all_bytes(medium[42], BS, 0xBB);
  all_bytes(medium[50], BS, 0xCC);
  memcpy(inode_snapshot, medium[INO_BLK], BS);

  /* 1. A full read: data, zeros, data. The 0xBB is the leak. */
  memset(rd, 0x77, sizeof(rd));
  rc = ext4_read(&fs, INO, 0u, rd, (UINT32)sizeof(rd));
  CHECK(rc == (INT64)sizeof(rd));
  CHECK(all_are(rd, 2u * BS, 0xAA));
  CHECK(all_are(rd + 2u * BS, 3u * BS, 0x00));
  CHECK(all_are(rd + 5u * BS, BS, 0xCC));
  /* The read must not have "fixed" the medium. */
  CHECK(all_are(medium[40], BS, 0xBB));
  CHECK(all_are(medium[41], BS, 0xBB));
  CHECK(all_are(medium[42], BS, 0xBB));

  /* 2. A read that starts in initialised data and crosses into the run. */
  memset(rd, 0x77, sizeof(rd));
  rc = ext4_read(&fs, INO, 2u * BS - 8u, rd, 32u);
  CHECK(rc == 32);
  CHECK(all_are(rd, 8u, 0xAA));
  CHECK(all_are(rd + 8u, 24u, 0x00));

  /* 3. Entirely inside the run, at an unaligned offset. */
  memset(rd, 0x77, sizeof(rd));
  rc = ext4_read(&fs, INO, 3u * BS + 100u, rd, 100u);
  CHECK(rc == 100);
  CHECK(all_are(rd, 100u, 0x00));

  /* 4. The map itself still locates the blocks: directories and the rollback
   *    collector walk the map, not the file's bytes. */
  {
    ext4_inode_t in;
    UINT64       phys = 0;

    CHECK(ext4_inode_read(&fs, INO, &in) == 0);
    for (i = 0; i < 3u; i++) {
      phys = 0;
      CHECK(ext4_map_block(&fs, INO, &in, 2u + i, &phys) == 1);
      CHECK(phys == 40u + i);
    }

    /* 5. A write that starts in the run is refused, and says so. */
    g_log_n = 0;
    g_log[0] = '\0';
    memset(payload, 0xDD, sizeof(payload));
    rc = ext4_write(&fs, INO, 2u * BS, payload, 16u);
    CHECK(rc == -1);
    CHECK(log_has("write into an unwritten extent is not supported; refused"));
    CHECK(allocs == 0u);
    CHECK(all_are(medium[40], BS, 0xBB));
    CHECK(all_are(medium[41], BS, 0xBB));
    CHECK(all_are(medium[42], BS, 0xBB));
    /* Refused before anything was published: the inode is byte-identical. */
    CHECK(memcmp(medium[INO_BLK], inode_snapshot, BS) == 0);

    /* 6. A write into initialised data still goes through. */
    g_log_n = 0;
    g_log[0] = '\0';
    memcpy(payload, "NOVUS", 5u);
    rc = ext4_write(&fs, INO, 5u * BS, payload, 5u);
    CHECK(rc == 5);
    CHECK(memcmp(medium[50], "NOVUS", 5u) == 0);
    CHECK(all_are(medium[50] + 5u, BS - 5u, 0xCC));
    CHECK(allocs == 0u);
    CHECK(g_log_n == 0u);

    /* 7. A write that crosses from data into the run: the first block lands,
     *    the run is refused, and the count says exactly how much landed. */
    memcpy(inode_snapshot, medium[INO_BLK], BS);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(payload, 0xEE, sizeof(payload));
    rc = ext4_write(&fs, INO, 2u * BS - 8u, payload, 16u);
    CHECK(rc == 8);
    CHECK(all_are(medium[31] + BS - 8u, 8u, 0xEE));
    CHECK(all_are(medium[40], BS, 0xBB));
    CHECK(log_has("write into an unwritten extent is not supported; refused"));

    /* 8. Reading past the end still answers 0, not a refusal. */
    rc = ext4_read(&fs, INO, 6u * BS, rd, 16u);
    CHECK(rc == 0);
  }

  printf("ext4 unwritten extent: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
