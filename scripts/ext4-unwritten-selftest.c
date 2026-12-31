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
 *   4. a partial write into an unwritten run splits that block into a written
 *      extent, leaves the rest of the run unwritten, and zeroes the part of
 *      the block the write does not cover;
 *   5. a write into initialised data still works;
 *   6. a write that crosses from initialised into unwritten data lands all of
 *      it, splitting the block it enters out of the run;
 *   7. a write that covers the run whole releases it - the bytes land, the run
 *      stops reading as zeros, and the extent keeps its start and its length;
 *   8. the bytes of a released run that the write does not cover read as zeros,
 *      not as whatever the medium still held;
 *   9. a sequential partial write coalesces into one written extent, a middle
 *      block split works when the leaf has room, a full root refuses before
 *      writing, a depth-1 leaf is edited in place, and a failed leaf write
 *      puts the old leaf back;
 *  10. a block write that fails half way through a released run puts the
 *      unwritten bit back and reports that nothing landed.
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

static int g_fail_blk = -1;

int ext4_blk_write(ext4_fs_t *f, UINT64 blk, const void *buf) {
  if (blk >= BLOCKS) {
    return -1;
  }
  if (g_fail_blk >= 0 && blk == (UINT64)g_fail_blk) {
    return -1; /* a medium that refuses one block, for the restore path */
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
  wr32(e + 8, (UINT32)(phys & 0xFFFFFFFFu));
  /* The high 16 bits sit between length and low block: put them back in the
   * right place (this test keeps all block numbers below 65536). */
  e[6] = (UINT8)((phys >> 32) & 0xFFu);
  e[7] = (UINT8)(((phys >> 32) >> 8) & 0xFFu);
}

static void get_extent(const UINT8 *node, UINT32 i, UINT32 *lblk,
                       UINT32 *raw_len, UINT64 *phys) {
  const UINT8 *e = node + 12u + i * 12u;

  *lblk = (UINT32)e[0] | ((UINT32)e[1] << 8) |
          ((UINT32)e[2] << 16) | ((UINT32)e[3] << 24);
  *raw_len = (UINT32)e[4] | ((UINT32)e[5] << 8);
  *phys = ((UINT64)e[6] | ((UINT64)e[7] << 8) << 32) |
          ((UINT64)e[8] | ((UINT64)e[9] << 8) |
           ((UINT64)e[10] << 16) | ((UINT64)e[11] << 24));
}

static UINT32 root_entries(void) {
  const UINT8 *h = medium[INO_BLK] + 0x28;

  return (UINT32)h[2] | ((UINT32)h[3] << 8);
}

static void root_extent(UINT32 i, UINT32 *lblk, UINT32 *raw_len,
                        UINT64 *phys) {
  get_extent(medium[INO_BLK] + 0x28, i, lblk, raw_len, phys);
}

static void put_index(UINT8 *node, UINT32 i, UINT32 lblk, UINT64 child) {
  UINT8 *e = node + 12u + i * 12u;

  wr32(e + 0, lblk);
  wr32(e + 4, (UINT32)(child & 0xFFFFFFFFu));
  wr16(e + 8, (UINT16)(child >> 32));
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

/* Two extents only, so a middle-block split has room in the 4-slot root. */
static void build_inode_two_runs(void) {
  UINT8 *p = medium[INO_BLK];
  UINT8 *root;

  memset(p, 0, BS);
  wr16(p + 0x00, 0x8180u);
  wr32(p + 0x04, 5u * BS);
  wr16(p + 0x1A, 1u);
  wr32(p + 0x1C, 5u * (BS / 512u));
  wr32(p + 0x20, 0u);
  root = p + 0x28;
  wr16(root + 0, EXT4_EXTENT_MAGIC);
  wr16(root + 2, 2u);
  wr16(root + 4, 4u);
  wr16(root + 6, 0u);
  wr32(root + 8, 11u);
  put_extent(root, 0, 0u, 2u, 30u);
  put_extent(root, 1, 2u, 3u | 0x8000u, 40u);
}

/* A depth-1 tree: the inode root points at leaf block 60. */
static void build_inode_depth1(void) {
  UINT8 *p = medium[INO_BLK];
  UINT8 *root;
  UINT8 *leaf = medium[60];

  memset(p, 0, BS);
  wr16(p + 0x00, 0x8180u);
  wr32(p + 0x04, 6u * BS);
  wr16(p + 0x1A, 1u);
  wr32(p + 0x1C, 6u * (BS / 512u));
  wr32(p + 0x20, 0u);
  root = p + 0x28;
  wr16(root + 0, EXT4_EXTENT_MAGIC);
  wr16(root + 2, 1u);
  wr16(root + 4, 4u);
  wr16(root + 6, 1u);
  wr32(root + 8, 11u);
  put_index(root, 0, 0u, 60u);

  memset(leaf, 0, BS);
  wr16(leaf + 0, EXT4_EXTENT_MAGIC);
  wr16(leaf + 2, 3u);
  wr16(leaf + 4, (UINT16)((BS - 12u) / 12u));
  wr16(leaf + 6, 0u);
  wr32(leaf + 8, 11u);
  put_extent(leaf, 0, 0u, 2u, 30u);
  put_extent(leaf, 1, 2u, 3u | 0x8000u, 40u);
  put_extent(leaf, 2, 5u, 1u, 50u);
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

    /* 5. A write into the first block of the run splits one block out of it:
     *    block 2 becomes written, blocks 3..4 stay unwritten and still read
     *    zero, and the rest of block 2 is zero rather than the old 0xBB. */
    g_log_n = 0;
    g_log[0] = '\0';
    memset(payload, 0xDD, sizeof(payload));
    rc = ext4_write(&fs, INO, 2u * BS, payload, 16u);
    CHECK(rc == 16);
    CHECK(g_log_n == 0u);
    CHECK(allocs == 0u);
    CHECK(all_are(medium[40], 16u, 0xDD));
    CHECK(all_are(medium[40] + 16u, BS - 16u, 0x00));
    CHECK(all_are(medium[41], BS, 0xBB));
    CHECK(all_are(medium[42], BS, 0xBB));
    CHECK(root_entries() == 4u);
    {
      UINT32 l = 0, r = 0;
      UINT64 ph = 0;

      root_extent(0, &l, &r, &ph);
      CHECK(l == 0u && r == 2u && ph == 30u);
      root_extent(1, &l, &r, &ph);
      CHECK(l == 2u && r == 1u && ph == 40u);
      root_extent(2, &l, &r, &ph);
      CHECK(l == 3u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 2u && ph == 41u);
      root_extent(3, &l, &r, &ph);
      CHECK(l == 5u && r == 1u && ph == 50u);
    }
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 16u, 0xDD));
    CHECK(all_are(rd + 16u, BS - 16u, 0x00));
    CHECK(all_are(rd + BS, 2u * BS, 0x00));

    /* 6. A write into initialised data still goes through. */
    build_inode();
    all_bytes(medium[30], BS, 0xAA);
    all_bytes(medium[31], BS, 0xAA);
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    all_bytes(medium[50], BS, 0xCC);
    g_log_n = 0;
    g_log[0] = '\0';
    memcpy(payload, "NOVUS", 5u);
    rc = ext4_write(&fs, INO, 5u * BS, payload, 5u);
    CHECK(rc == 5);
    CHECK(memcmp(medium[50], "NOVUS", 5u) == 0);
    CHECK(all_are(medium[50] + 5u, BS - 5u, 0xCC));
    CHECK(allocs == 0u);
    CHECK(g_log_n == 0u);

    /* 7. A write that crosses from data into the run lands all 16 bytes: the
     *    initialised tail keeps its prefix and block 2 is split out of the run
     *    with the bytes the write does not cover zeroed. */
    g_log_n = 0;
    g_log[0] = '\0';
    memset(payload, 0xEE, sizeof(payload));
    rc = ext4_write(&fs, INO, 2u * BS - 8u, payload, 16u);
    CHECK(rc == 16);
    CHECK(g_log_n == 0u);
    CHECK(allocs == 0u);
    CHECK(all_are(medium[31], BS - 8u, 0xAA));
    CHECK(all_are(medium[31] + BS - 8u, 8u, 0xEE));
    CHECK(all_are(medium[40], 8u, 0xEE));
    CHECK(all_are(medium[40] + 8u, BS - 8u, 0x00));
    CHECK(all_are(medium[41], BS, 0xBB));
    CHECK(all_are(medium[42], BS, 0xBB));
    CHECK(root_entries() == 4u);

    /* 8. Reading past the end still answers 0, not a refusal. */
    rc = ext4_read(&fs, INO, 6u * BS, rd, 16u);
    CHECK(rc == 0);

    /* 9. A write that covers the whole run releases it: the bytes land, the
     *    blocks stop reading as zeros, and the extent keeps its start and its
     *    length. This is the case a copy onto a fallocate()d file needs. */
    build_inode();
    all_bytes(medium[30], BS, 0xAA);
    all_bytes(medium[31], BS, 0xAA);
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    all_bytes(medium[50], BS, 0xCC);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(rd, 0xEE, 3u * BS);
    rc = ext4_write(&fs, INO, 2u * BS, rd, 3u * BS);
    CHECK(rc == 3u * BS);
    CHECK(allocs == 0u);
    CHECK(g_log_n == 0u);
    CHECK(all_are(medium[40], BS, 0xEE));
    CHECK(all_are(medium[41], BS, 0xEE));
    CHECK(all_are(medium[42], BS, 0xEE));
    CHECK(all_are(medium[30], BS, 0xAA));
    CHECK(all_are(medium[50], BS, 0xCC));
    CHECK(medium[INO_BLK][0x44] == 3u);            /* ee_len 3, */
    CHECK((medium[INO_BLK][0x45] & 0x80u) == 0u);  /* no unwritten bit */
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 3u * BS, 0xEE));

    /* 10. A write that starts mid-block inside the run still covers it whole
     *     (blocks 2..4), so it is allowed - and the bytes it does not cover
     *     must read as zeros, not as the stale 0xBB the medium still held. */
    build_inode();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(rd, 0xEE, 3u * BS);
    rc = ext4_write(&fs, INO, 2u * BS + 100u, rd, 3u * BS - 100u);
    CHECK(rc == (INT64)(3u * BS - 100u));
    CHECK(all_are(medium[40], 100u, 0x00));
    CHECK(all_are(medium[40] + 100u, BS - 100u, 0xEE));
    CHECK(all_are(medium[41], BS, 0xEE));
    CHECK(all_are(medium[42], BS, 0xEE));
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 100u, 0x00));
    CHECK(all_are(rd + 100u, 3u * BS - 100u, 0xEE));

    /* 11. A write covering blocks 2..3 of the run splits in two passes and
     *     coalesces them into one written extent; block 4 stays unwritten.
     *     The run had 3 entries in a 4-slot root and still ends with 4. */
    build_inode();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(rd, 0xEE, 3u * BS);
    rc = ext4_write(&fs, INO, 2u * BS, rd, 2u * BS);   /* blocks 2-3 of 3 */
    CHECK(rc == 2u * BS);
    CHECK(g_log_n == 0u);
    CHECK(allocs == 0u);
    CHECK(all_are(medium[40], BS, 0xEE));
    CHECK(all_are(medium[41], BS, 0xEE));
    CHECK(all_are(medium[42], BS, 0xBB));
    CHECK(root_entries() == 4u);
    {
      UINT32 l = 0, r = 0;
      UINT64 ph = 0;

      root_extent(1, &l, &r, &ph);
      CHECK(l == 2u && r == 2u && ph == 40u);
      root_extent(2, &l, &r, &ph);
      CHECK(l == 4u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 1u && ph == 42u);
    }
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 2u * BS, 0xEE));
    CHECK(all_are(rd + 2u * BS, BS, 0x00));

    /* 12. A write that starts in initialised data and reaches the end of the
     *     run is allowed too, and the block it starts in keeps its prefix. */
    build_inode();
    all_bytes(medium[31], BS, 0xAA);
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    memset(rd, 0xEE, 4u * BS);
    rc = ext4_write(&fs, INO, 1u * BS + 100u, rd, 4u * BS - 100u);
    CHECK(rc == (INT64)(4u * BS - 100u));
    CHECK(all_are(medium[31], 100u, 0xAA));
    CHECK(all_are(medium[31] + 100u, BS - 100u, 0xEE));
    CHECK(all_are(medium[40], BS, 0xEE));
    CHECK(all_are(medium[41], BS, 0xEE));
    CHECK(all_are(medium[42], BS, 0xEE));
    CHECK((medium[INO_BLK][0x45] & 0x80u) == 0u);

    /* 13. A block write that fails half way through a released run puts the
     *     bit back and reports that nothing landed: blocks the caller is not
     *     told about may not become visible. */
    build_inode();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    g_log_n = 0;
    g_log[0] = '\0';
    g_fail_blk = 41;
    memset(rd, 0xEE, 3u * BS);
    rc = ext4_write(&fs, INO, 2u * BS, rd, 3u * BS);
    g_fail_blk = -1;
    CHECK(rc == -1);
    CHECK((medium[INO_BLK][0x45] & 0x80u) != 0u);
    CHECK(log_has("unwritten run flag not restored") == 0);
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 3u * BS, 0x00));

    /* 14. A write to a block in the middle of a run needs room for prefix,
     *     written block and suffix. With two extents in the root it fits:
     *     blocks 2 and 4 stay unwritten and read zero, block 3 is written. */
    build_inode_two_runs();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(rd, 0xEE, BS);
    rc = ext4_write(&fs, INO, 3u * BS, rd, BS);
    CHECK(rc == BS);
    CHECK(g_log_n == 0u);
    CHECK(allocs == 0u);
    CHECK(all_are(medium[40], BS, 0xBB));
    CHECK(all_are(medium[41], BS, 0xEE));
    CHECK(all_are(medium[42], BS, 0xBB));
    CHECK(root_entries() == 4u);
    {
      UINT32 l = 0, r = 0;
      UINT64 ph = 0;

      root_extent(1, &l, &r, &ph);
      CHECK(l == 2u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 1u && ph == 40u);
      root_extent(2, &l, &r, &ph);
      CHECK(l == 3u && r == 1u && ph == 41u);
      root_extent(3, &l, &r, &ph);
      CHECK(l == 4u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 1u && ph == 42u);
    }
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, BS, 0x00));
    CHECK(all_are(rd + BS, BS, 0xEE));
    CHECK(all_are(rd + 2u * BS, BS, 0x00));

    /* 15. A full root has no room for a middle-block split. The dry check
     *     refuses before the data block is written, leaving the medium and
     *     the inode byte-identical. */
    build_inode();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    memcpy(inode_snapshot, medium[INO_BLK], BS);
    g_log_n = 0;
    g_log[0] = '\0';
    memset(rd, 0xEE, BS);
    rc = ext4_write(&fs, INO, 3u * BS, rd, BS);
    CHECK(rc == -1);
    CHECK(log_has("unwritten extent leaf full; write refused"));
    CHECK(allocs == 0u);
    CHECK(all_are(medium[40], BS, 0xBB));
    CHECK(all_are(medium[41], BS, 0xBB));
    CHECK(all_are(medium[42], BS, 0xBB));
    CHECK(memcmp(medium[INO_BLK], inode_snapshot, BS) == 0);

    /* 16. Depth-1 tree: the split rewrites the leaf block, not the inode root,
     *     and the leaf keeps its checksum-able header with 4 entries. */
    build_inode_depth1();
    all_bytes(medium[30], BS, 0xAA);
    all_bytes(medium[31], BS, 0xAA);
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    all_bytes(medium[50], BS, 0xCC);
    memcpy(payload, "NOVUS-SPLIT", 11u);
    g_log_n = 0;
    g_log[0] = '\0';
    rc = ext4_write(&fs, INO, 2u * BS, payload, 11u);
    CHECK(rc == 11);
    CHECK(g_log_n == 0u);
    CHECK(allocs == 0u);
    memcpy(rd, medium[40], 11u);
    CHECK(memcmp(rd, "NOVUS-SPLIT", 11u) == 0);
    CHECK(all_are(medium[40] + 11u, BS - 11u, 0x00));
    CHECK(all_are(medium[41], BS, 0xBB));
    CHECK(all_are(medium[42], BS, 0xBB));
    {
      const UINT8 *h = medium[60];
      UINT32 ents = (UINT32)h[2] | ((UINT32)h[3] << 8);
      UINT32 l = 0, r = 0;
      UINT64 ph = 0;

      CHECK(ents == 4u);
      get_extent(h, 1, &l, &r, &ph);
      CHECK(l == 2u && r == 1u && ph == 40u);
      get_extent(h, 2, &l, &r, &ph);
      CHECK(l == 3u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 2u && ph == 41u);
    }
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, BS) == (INT64)BS);
    CHECK(memcmp(rd, "NOVUS-SPLIT", 11u) == 0);
    CHECK(all_are(rd + 11u, BS - 11u, 0x00));

    /* 17. A failed leaf write during the split puts the old leaf back and
     *     reports nothing landed; the extent stays unwritten and reads zero. */
    build_inode_depth1();
    all_bytes(medium[40], BS, 0xBB);
    all_bytes(medium[41], BS, 0xBB);
    all_bytes(medium[42], BS, 0xBB);
    g_log_n = 0;
    g_log[0] = '\0';
    g_fail_blk = 60;
    memset(payload, 0xEE, 16u);
    rc = ext4_write(&fs, INO, 2u * BS, payload, 16u);
    g_fail_blk = -1;
    CHECK(rc == -1);
    CHECK(log_has("unwritten extent split failed; refused"));
    {
      const UINT8 *h = medium[60];
      UINT32 ents = (UINT32)h[2] | ((UINT32)h[3] << 8);
      UINT32 l = 0, r = 0;
      UINT64 ph = 0;

      CHECK(ents == 3u);
      get_extent(h, 1, &l, &r, &ph);
      CHECK(l == 2u && (r & 0x8000u) != 0u && (r & 0x7FFFu) == 3u && ph == 40u);
    }
    memset(rd, 0x77, sizeof(rd));
    CHECK(ext4_read(&fs, INO, 2u * BS, rd, 3u * BS) == (INT64)(3u * BS));
    CHECK(all_are(rd, 3u * BS, 0x00));
  }

  printf("ext4 unwritten extent: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
