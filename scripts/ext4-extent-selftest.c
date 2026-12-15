/**
 * Novus OS - ext4 extent tree self test (host).
 *
 * Runs the real fs/ext4/inode.c against a RAM disk with a stubbed allocator,
 * so the tree surgery can be checked without a kernel: a full depth-0 inode
 * has to be promoted to depth 1 when the fifth run arrives, the leaf has to
 * stay sorted, the reader has to resolve every run through the new index, and
 * truncate has to free the data blocks and the leaf.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "ext4.h"
#include "ext4_int.h"

#define BLOCKS 512u

static UINT8 medium[BLOCKS][EXT4_BLOCK_MAX];
static ext4_fs_t fs;
static UINT32 checks, failures;
static UINT32 allocs, frees;
static UINT64 next_block;
static UINT64 freed[64];
static UINT32 freed_n;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }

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
  if (next_block >= BLOCKS) {
    return -1;
  }
  allocs++;
  *out = next_block++;
  return 0;
}

int ext4_free_block(ext4_fs_t *f, UINT64 blk) {
  (void)f;
  if (freed_n < sizeof(freed) / sizeof(freed[0])) {
    freed[freed_n++] = blk;
  }
  frees++;
  return 0;
}

/* Every inode of this test lives at the start of block 10. */
UINT64 ext4_inode_block(const ext4_fs_t *f, UINT32 ino) {
  (void)f;
  (void)ino;
  return 10;
}

static void wr16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)(v >> 8);
}

static void wr32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static UINT16 rd16(const UINT8 *p) {
  return (UINT16)(p[0] | ((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static void put_extent(UINT8 *node, UINT32 i, UINT32 lblk, UINT32 len,
                       UINT64 phys) {
  UINT8 *e = node + 12u + i * 12u;

  wr32(e + 0, lblk);
  wr16(e + 4, (UINT16)len);
  wr16(e + 6, (UINT16)(phys >> 32));
  wr32(e + 8, (UINT32)(phys & 0xFFFFFFFFu));
}

int main(void) {
  ext4_inode_t in;
  UINT8       *root;
  UINT32       i;
  int          rc;

  memset(&fs, 0, sizeof(fs));
  memset(medium, 0, sizeof(medium));
  fs.block_size = EXT4_BLOCK_MAX;
  fs.block_shift = 2;
  fs.inodes_per_group = 16;
  fs.inode_size = 256;
  fs.blocks_count = BLOCKS;
  next_block = 200;

  /* A depth-0 tree with four single-block runs: the inode's own node is full,
   * so the fifth run has nowhere to go but a leaf block. */
  memset(&in, 0, sizeof(in));
  root = in.i_block;
  wr16(root + 0, EXT4_EXTENT_MAGIC);
  wr16(root + 2, EXT4_EXTENTS_PER_LEAF);
  wr16(root + 4, EXT4_EXTENTS_PER_LEAF);
  wr16(root + 6, 0);
  wr32(root + 8, 7u);
  for (i = 0; i < EXT4_EXTENTS_PER_LEAF; i++) {
    put_extent(root, i, i, 1, 100u + i);
  }
  in.size = EXT4_EXTENTS_PER_LEAF * fs.block_size;

  rc = ext4_add_extent(&fs, 1, &in, 4, 1, 104);
  CHECK(rc == 0);
  CHECK(allocs == 1);
  CHECK(frees == 0);
  CHECK(next_block == 201);

  /* The inode is an index now: one entry, pointing at the fresh leaf, and the
   * generation it carried is preserved. */
  CHECK(rd16(in.i_block + 6) == 1);
  CHECK(rd16(in.i_block + 2) == 1);
  CHECK(rd32(in.i_block + 8) == 7u);
  CHECK(rd32(in.i_block + 12) == 0u);
  CHECK(rd32(in.i_block + 16) == 200u);
  CHECK(rd16(in.i_block + 20) == 0u);
  /* One leaf block now belongs to the inode, so i_blocks has to count it -
   * once. Every leaf counted twice makes e2fsck rewrite the field. */
  CHECK(in.blocks == fs.block_size / 512u);

  /* The leaf kept every run, in order, with the new one last. */
  CHECK(rd16(medium[200] + 0) == EXT4_EXTENT_MAGIC);
  CHECK(rd16(medium[200] + 2) == 5);
  CHECK(rd16(medium[200] + 6) == 0);
  for (i = 0; i < 5; i++) {
    const UINT8 *e = medium[200] + 12u + i * 12u;

    CHECK(rd32(e + 0) == i);
    CHECK(rd16(e + 4) == 1);
    CHECK(rd32(e + 8) == 100u + i);
  }

  /* The reader walks the index and finds all five runs; block 5 is a hole. */
  for (i = 0; i < 5; i++) {
    UINT64 phys = 0;
    int    mrc = ext4_map_block(&fs, 1u, &in, i, &phys);

    if (mrc != 1 || phys != 100u + i) {
      fprintf(stderr, "map lblk=%u rc=%d phys=%llu\n", i, mrc,
              (unsigned long long)phys);
    }
    CHECK(mrc == 1);
    CHECK(phys == 100u + i);
  }
  {
    UINT64 phys = 0;

    CHECK(ext4_map_block(&fs, 1u, &in, 5, &phys) == 0);
  }

  /* A sixth run goes into the existing leaf: no second block is allocated. */
  rc = ext4_add_extent(&fs, 1, &in, 5, 1, 105);
  CHECK(rc == 0);
  CHECK(allocs == 1);
  CHECK(rd16(medium[200] + 2) == 6);
  {
    UINT64 phys = 0;

    CHECK(ext4_map_block(&fs, 1u, &in, 5, &phys) == 1);
    CHECK(phys == 105u);
  }

  /* A depth-1 inode whose one leaf is completely full. The next run cannot
   * go into that leaf, so a second leaf is allocated and the inode's index
   * grows to two entries. i_blocks must grow by exactly one block: the
   * promotion path used to add it twice, and a fragmented file then claimed
   * a block it did not own. */
  {
    ext4_inode_t in2;
    UINT8       *r2 = in2.i_block;
    UINT32       leaf_max = (fs.block_size - 12u) / 12u;

    memset(&in2, 0, sizeof(in2));
    wr16(r2 + 0, EXT4_EXTENT_MAGIC);
    wr16(r2 + 2, 1);
    wr16(r2 + 4, EXT4_EXTENTS_PER_LEAF);
    wr16(r2 + 6, 1); /* depth 1: i_block holds index entries */
    wr32(r2 + 8, 3u); /* generation */
    wr32(r2 + 12, 0u); /* the leaf's first logical block */
    wr32(r2 + 16, 300u); /* the leaf's physical block */
    wr16(r2 + 20, 0u);
    memset(medium[300], 0, fs.block_size);
    wr16(medium[300] + 0, EXT4_EXTENT_MAGIC);
    wr16(medium[300] + 2, (UINT16)leaf_max);
    wr16(medium[300] + 4, (UINT16)leaf_max);
    wr16(medium[300] + 6, 0);
    for (i = 0; i < leaf_max; i++) {
      put_extent(medium[300], i, i, 1, 1000u + i);
    }
    in2.blocks = fs.block_size / 512u; /* the leaf it already has */
    in2.size = (UINT64)leaf_max * fs.block_size;

    allocs = 0;
    rc = ext4_add_extent(&fs, 2, &in2, leaf_max, 1, 5000u);
    CHECK(rc == 0);
    CHECK(allocs == 1);
    CHECK(in2.blocks == 2u * (fs.block_size / 512u));
    CHECK(rd16(in2.i_block + 2) == 2);
    {
      UINT64 phys = 0;

      CHECK(ext4_map_block(&fs, 1u, &in2, leaf_max, &phys) == 1);
      CHECK(phys == 5000u);
    }
  }

  /* A full leaf that receives a run from the middle of its own range. The
   * new run cannot get a leaf of its own with the run's key: that key would
   * sit before the old leaf's last runs, and the reader would look for them in
   * the new leaf and answer "hole". The runs have to be split in half, and the
   * new index entry inserted in key order. */
  {
    ext4_inode_t in3;
    UINT8       *r3 = in3.i_block;
    UINT32       leaf_max = (fs.block_size - 12u) / 12u;
    UINT64       phys = 0;

    memset(&in3, 0, sizeof(in3));
    wr16(r3 + 0, EXT4_EXTENT_MAGIC);
    wr16(r3 + 2, 2);
    wr16(r3 + 4, EXT4_EXTENTS_PER_LEAF);
    wr16(r3 + 6, 1); /* depth 1 */
    wr32(r3 + 8, 5u); /* generation */
    wr32(r3 + 12, 0u); /* leaf 300 covers logical 0.. */
    wr32(r3 + 16, 300u);
    wr16(r3 + 20, 0u);
    wr32(r3 + 24, 400u); /* leaf 301 covers logical 400.. */
    wr32(r3 + 28, 301u);
    wr16(r3 + 32, 0u);

    /* Leaf 300: every run single-block, covering 6..345, so logical block 5
     * is a hole inside its range. */
    memset(medium[300], 0, fs.block_size);
    wr16(medium[300] + 0, EXT4_EXTENT_MAGIC);
    wr16(medium[300] + 2, (UINT16)leaf_max);
    wr16(medium[300] + 4, (UINT16)leaf_max);
    wr16(medium[300] + 6, 0);
    for (i = 0; i < leaf_max; i++) {
      put_extent(medium[300], i, 6u + i, 1, 2000u + i);
    }
    memset(medium[301], 0, fs.block_size);
    wr16(medium[301] + 0, EXT4_EXTENT_MAGIC);
    wr16(medium[301] + 2, 1);
    wr16(medium[301] + 4, (UINT16)leaf_max);
    wr16(medium[301] + 6, 0);
    put_extent(medium[301], 0, 400u, 1, 4000u);

    in3.blocks = 2u * (fs.block_size / 512u);
    in3.size = 400u * fs.block_size;
    allocs = 0;
    rc = ext4_add_extent(&fs, 3, &in3, 5, 1, 6000u);
    CHECK(rc == 0);
    CHECK(allocs == 1); /* one new leaf, nothing else */
    CHECK(in3.blocks == 3u * (fs.block_size / 512u));
    /* Index: three entries, ascending keys, the new leaf between the others. */
    CHECK(rd16(in3.i_block + 2) == 3);
    CHECK(rd32(in3.i_block + 12) == 0u);
    CHECK(rd32(in3.i_block + 16) == 300u);
    CHECK(rd32(in3.i_block + 24) == 175u); /* first run the split moved */
    CHECK(rd32(in3.i_block + 28) == 202u); /* the fresh leaf */
    CHECK(rd32(in3.i_block + 36) == 400u);
    CHECK(rd32(in3.i_block + 40) == 301u);
    /* The two leaves now cover disjoint, ordered ranges: the new run fills the
     * hole in the old leaf, the tail of the old range moves to the new leaf. */
    CHECK(rd16(medium[300] + 2) == 170);
    CHECK(rd32(medium[300] + 12) == 5u);
    CHECK(rd32(medium[300] + 20) == 6000u);
    CHECK(rd32(medium[300] + 24) == 6u);
    CHECK(rd32(medium[300] + 12u + 169u * 12u) == 174u);
    CHECK(rd16(medium[202] + 2) == 171);
    CHECK(rd32(medium[202] + 12) == 175u);
    CHECK(rd32(medium[202] + 20) == 2169u);
    CHECK(rd32(medium[202] + 12u + 170u * 12u) == 345u);
    /* The reader finds the new run, both halves of the old leaf and the
     * untouched second leaf; 399 is still a hole. */
    CHECK(ext4_map_block(&fs, 1u, &in3, 5, &phys) == 1 && phys == 6000u);
    CHECK(ext4_map_block(&fs, 1u, &in3, 100, &phys) == 1 && phys == 2094u);
    CHECK(ext4_map_block(&fs, 1u, &in3, 170, &phys) == 1 && phys == 2164u);
    CHECK(ext4_map_block(&fs, 1u, &in3, 345, &phys) == 1 && phys == 2339u);
    CHECK(ext4_map_block(&fs, 1u, &in3, 400, &phys) == 1 && phys == 4000u);
    CHECK(ext4_map_block(&fs, 1u, &in3, 399, &phys) == 0);
  }

  /* Put the inode where the reader looks for it - block 10, offset 0, laid
   * out the way ext4 does (size at 0x04, i_block at 0x28) - then truncate:
   * six data blocks and the leaf have to be freed. */
  {
    UINT8 *raw = medium[10];

    memset(raw, 0, fs.block_size);
    wr16(raw + 0x00, 0100644);
    wr16(raw + 0x1A, 1);
    wr32(raw + 0x04, (UINT32)(6u * fs.block_size));
    memcpy(raw + 0x28, in.i_block, sizeof(in.i_block));
  }
  frees = 0;
  freed_n = 0;
  rc = ext4_inode_truncate(&fs, 1);
  CHECK(rc == 0);
  if (frees != 7u) {
    fprintf(stderr, "truncate freed %u blocks\n", frees);
  }
  CHECK(frees == 7);
  {
    int saw_leaf = 0;

    for (i = 0; i < freed_n; i++) {
      if (freed[i] == 200u) {
        saw_leaf = 1;
      }
    }
    CHECK(saw_leaf == 1);
  }

  /* A depth-2 tree: the inode's index points at an index block, which points
   * at a leaf. Linux makes this shape for a large fragmented file. The old
   * truncate knew depth 0 and "anything else is a leaf", so it read the inner
   * index as a leaf: an index entry's child pointer became an extent's
   * physical block and blocks belonging to other files were handed back to
   * the allocator. */
  {
    ext4_inode_t in4;
    UINT8       *r4 = in4.i_block;
    UINT8       *raw = medium[10];
    UINT64       phys = 0;
    UINT32       leaf_max = (fs.block_size - 12u) / 12u;

    memset(&in4, 0, sizeof(in4));
    wr16(r4 + 0, EXT4_EXTENT_MAGIC);
    wr16(r4 + 2, 1); /* one child */
    wr16(r4 + 4, EXT4_EXTENTS_PER_LEAF);
    wr16(r4 + 6, 2); /* depth 2 */
    wr32(r4 + 8, 11u);
    wr32(r4 + 12, 0u); /* the child's lowest logical block */
    wr32(r4 + 16, 500u); /* the inner index block */
    wr16(r4 + 20, 0u);

    memset(medium[500], 0, fs.block_size);
    wr16(medium[500] + 0, EXT4_EXTENT_MAGIC);
    wr16(medium[500] + 2, 1);
    wr16(medium[500] + 4, (UINT16)leaf_max);
    wr16(medium[500] + 6, 1); /* depth 1 */
    wr32(medium[500] + 8, 12u);
    wr32(medium[500] + 12, 0u);
    wr32(medium[500] + 16, 501u); /* the leaf */
    wr16(medium[500] + 20, 0u);

    memset(medium[501], 0, fs.block_size);
    wr16(medium[501] + 0, EXT4_EXTENT_MAGIC);
    wr16(medium[501] + 2, 2);
    wr16(medium[501] + 4, (UINT16)leaf_max);
    wr16(medium[501] + 6, 0);
    put_extent(medium[501], 0, 0, 2, 300u); /* blocks 300, 301 */
    put_extent(medium[501], 1, 7, 3, 400u); /* blocks 400..402 */

    /* The reader already walks any depth; it has to see both runs. */
    CHECK(ext4_map_block(&fs, 1u, &in4, 1, &phys) == 1 && phys == 301u);
    CHECK(ext4_map_block(&fs, 1u, &in4, 8, &phys) == 1 && phys == 401u);

    memset(raw, 0, fs.block_size);
    wr16(raw + 0x00, 0100644);
    wr16(raw + 0x1A, 1);
    wr32(raw + 0x04, (UINT32)(10u * fs.block_size));
    memcpy(raw + 0x28, in4.i_block, sizeof(in4.i_block));

    frees = 0;
    freed_n = 0;
    CHECK(ext4_inode_can_free(&fs, 1) == 1);
    rc = ext4_inode_truncate(&fs, 1);
    CHECK(rc == 0);
    /* Five data blocks, the leaf and the inner index - nothing else. */
    if (frees != 7u) {
      fprintf(stderr, "depth-2 truncate freed %u blocks\n", frees);
    }
    CHECK(frees == 7u);
    {
      static const UINT64 want[7] = {300u, 301u, 400u, 401u, 402u, 501u, 500u};
      UINT32 w;

      for (w = 0; w < 7u; w++) {
        int    saw = 0;
        UINT32 f;

        for (f = 0; f < freed_n; f++) {
          if (freed[f] == want[w]) {
            saw = 1;
          }
        }
        if (!saw) {
          fprintf(stderr, "depth-2 truncate did not free %llu\n",
                  (unsigned long long)want[w]);
        }
        CHECK(saw == 1);
      }
    }
  }

  /* A depth-3 tree is past what the walker understands. It must be refused
   * with the inode untouched: guessing would free whatever the child pointers
   * happen to name. */
  {
    ext4_inode_t in5;
    UINT8       *r5 = in5.i_block;
    UINT8       *raw = medium[10];

    memset(&in5, 0, sizeof(in5));
    wr16(r5 + 0, EXT4_EXTENT_MAGIC);
    wr16(r5 + 2, 1);
    wr16(r5 + 4, EXT4_EXTENTS_PER_LEAF);
    wr16(r5 + 6, 3); /* depth 3 */
    wr32(r5 + 8, 12u);
    wr32(r5 + 12, 0u);
    wr32(r5 + 16, 500u);
    wr16(r5 + 20, 0u);

    memset(raw, 0, fs.block_size);
    wr16(raw + 0x00, 0100644);
    wr16(raw + 0x1A, 1);
    wr32(raw + 0x04, (UINT32)(10u * fs.block_size));
    memcpy(raw + 0x28, in5.i_block, sizeof(in5.i_block));

    frees = 0;
    freed_n = 0;
    CHECK(ext4_inode_can_free(&fs, 1) == 0);
    CHECK(ext4_inode_truncate(&fs, 1) == -1);
    if (frees != 0u) {
      fprintf(stderr, "depth-3 truncate freed %u blocks\n", frees);
    }
    CHECK(frees == 0u);
    /* The inode still carries its tree and its size. */
    CHECK(rd16(raw + 0x28 + 6) == 3);
    CHECK(rd32(raw + 0x04) == 10u * fs.block_size);
  }

  printf("ext4 extent selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
