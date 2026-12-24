/**
 * Novus OS - ext4 block-mapped inode self test (host).
 *
 * ext2/ext3 volumes, and inodes written before a volume was upgraded to
 * extents, keep their blocks in a classic block map: twelve direct pointers in
 * i_block plus single/double/triple indirect blocks. Three shapes used to go
 * wrong: treating "no extent header" as "nothing to walk" dropped the name and
 * left every block (and every indirect block above them) marked used for good;
 * refusing the map outright left the file undeletable; and the read path walked
 * extent trees only, so such a file could be stat'ed and deleted but never
 * read. All three are covered here, together with growing the map - a write
 * past the last mapped block appends a block through the direct slots or one of
 * the three trees - and the address past the triple indirection, which no block
 * map can name.
 *
 * The fixtures are built by allocating real blocks, filling the indirect
 * pointer blocks by hand and rewriting the inode into the block-map shape, so
 * the test needs no external tools. The bitmap is the authority throughout:
 * every assertion about a release is checked against fs.free_blocks.
 */

#include <stdio.h>
#include <stdlib.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8   *g_img;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { fputs(s, stderr); }
void kputs_hex(UINT64 v) { fprintf(stderr, "%llx", (unsigned long long)v); }
void kputs_dec(UINT64 v) { fprintf(stderr, "%llu", (unsigned long long)v); }
void panic(const char *s) { fprintf(stderr, "panic: %s\n", s); exit(2); }

void *kmalloc(UINT64 size) {
  void *p = calloc(1, (size_t)size);
  if (p == NULL) {
    fprintf(stderr, "oom\n");
    exit(2);
  }
  return p;
}
void kfree(void *p) { free(p); }

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) { (void)bytes; return NULL; }

static int img_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_img + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int img_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (sector + count > g_sectors) {
    return -1;
  }
  memcpy(g_img + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return img_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return img_write(dev->ctx, sector, count, buf);
}

static UINT32 g_seen;
static void list_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  (void)name;
  g_seen++;
}

static UINT32 get_le16(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8);
}

static UINT32 get_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static void put_le32(UINT8 *p, UINT32 v) {  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

/* Rewrite `ino` into a block-mapped inode: `map` is the 60-byte i_block image
 * the caller prepared, `blocks` the i_blocks field (512-byte units). */
static int set_block_map(ext4_fs_t *fs, UINT32 ino, const UINT8 *map,
                         UINT32 blocks, UINT64 size) {
  ext4_inode_t in;

  if (ext4_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  memcpy(in.i_block, map, sizeof(in.i_block));
  in.blocks = blocks;
  in.size = size;
  in.flags &= ~EXT4_INODE_FLAG_EXTENTS;
  return ext4_inode_write(fs, ino, &in);
}

/* Write one pointer block: `ptrs[i]` is the i-th block number, zero for a
 * hole. The whole block is rewritten, so the fixture owns every byte. */
static UINT8 g_ibuf[EXT4_BLOCK_MAX];

static int put_ptr_block(ext4_fs_t *fs, UINT64 blk, const UINT64 *ptrs,
                         UINT32 n) {
  UINT32 i;

  memset(g_ibuf, 0, sizeof(g_ibuf));
  for (i = 0; i < n; i++) {
    put_le32(g_ibuf + i * 4u, (UINT32)ptrs[i]);
  }
  return ext4_blk_write(fs, blk, g_ibuf);
}

static UINT32 sectors_per_block(const ext4_fs_t *fs) {
  /* A block occupies whole 512-byte sectors even when the formatter picks a
   * block size that is not a power of two (this one uses 1000-byte blocks for
   * tiny volumes), so round up. */
  return (fs->block_size + 511u) / 512u;
}

int main(void) {
  ext4_fs_t fs;
  UINT8     pattern[5000];
  UINT64    bytes = 8u * 1024u * 1024u;
  UINT32    i;

  g_sectors = bytes / 512u;
  g_img = (UINT8 *)calloc(1, (size_t)bytes);
  if (g_img == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "blockmap";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = img_read;
  g_dev.write = img_write;

  if (ext4_format(&fs, &g_dev, bytes) != 0) {
    fprintf(stderr, "FORMAT FAILED\n");
    return 1;
  }
  if (ext4_mount(&fs, &g_dev) != 0) {
    fprintf(stderr, "MOUNT FAILED\n");
    return 1;
  }
  CHECK(fs.read_only == 0u);

  /* Logical offsets beyond 4 and 100 GiB on a small sparse image. */
  {
    const UINT64 edges[] = { (4ULL << 30) + 17, (100ULL << 30) + 31 };
    UINT32 ino = ext4_creat(&fs, fs.root_ino, "wide.bin");
    UINT8 value[4];
    UINT64 size = 0;
    CHECK(ino != 0);
    for (UINT32 j = 0; j < 2; j++)
      CHECK(ext4_write(&fs, ino, edges[j], "wide", 4) == 4);
    CHECK(ext4_stat(&fs, ino, &size, NULL) == 0 && size == edges[1] + 4);
    ext4_unmount(&fs);
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    for (UINT32 j = 0; j < 2; j++) {
      CHECK(ext4_read(&fs, ino, edges[j], value, 4) == 4);
      CHECK(memcmp(value, "wide", 4) == 0);
      CHECK(ext4_read(&fs, ino, edges[j] - fs.block_size, value, 4) == 4);
      CHECK(memcmp(value, "\0\0\0\0", 4) == 0);
    }
    CHECK(ext4_stat(&fs, ino, &size, NULL) == 0 && size == edges[1] + 4);
    CHECK(ext4_unlink(&fs, fs.root_ino, "wide.bin") == 0);
  }

  /* A full four-level map: two direct blocks, a single indirect tree with two
   * data blocks, a double indirect tree with two, and a triple indirect tree
   * with one. That is the deepest shape ext2 ever writes, and it makes the
   * release walk hold three pointer blocks at once. */
  {
    UINT8  map[60];
    UINT64 direct[2];
    UINT64 single, single_d[2];
    UINT64 dbl, dbl_mid, dbl_d[2];
    UINT64 trp, trp_b, trp_c, trp_d;
    UINT64 owners[13];
    UINT32 n = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;
    UINT32 spb = 0;

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    spb = sectors_per_block(&fs);

    CHECK(ext4_alloc_block(&fs, &direct[0]) == 0);
    owners[n++] = direct[0];
    CHECK(ext4_alloc_block(&fs, &direct[1]) == 0);
    owners[n++] = direct[1];

    CHECK(ext4_alloc_block(&fs, &single) == 0);
    owners[n++] = single;
    for (i = 0; i < 2u; i++) {
      CHECK(ext4_alloc_block(&fs, &single_d[i]) == 0);
      owners[n++] = single_d[i];
    }
    CHECK(put_ptr_block(&fs, single, single_d, 2u) == 0);

    CHECK(ext4_alloc_block(&fs, &dbl) == 0);
    owners[n++] = dbl;
    CHECK(ext4_alloc_block(&fs, &dbl_mid) == 0);
    owners[n++] = dbl_mid;
    for (i = 0; i < 2u; i++) {
      CHECK(ext4_alloc_block(&fs, &dbl_d[i]) == 0);
      owners[n++] = dbl_d[i];
    }
    CHECK(put_ptr_block(&fs, dbl_mid, dbl_d, 2u) == 0);
    {
      UINT64 mid[1];

      mid[0] = dbl_mid;
      CHECK(put_ptr_block(&fs, dbl, mid, 1u) == 0);
    }

    CHECK(ext4_alloc_block(&fs, &trp) == 0);
    owners[n++] = trp;
    CHECK(ext4_alloc_block(&fs, &trp_b) == 0);
    owners[n++] = trp_b;
    CHECK(ext4_alloc_block(&fs, &trp_c) == 0);
    owners[n++] = trp_c;
    CHECK(ext4_alloc_block(&fs, &trp_d) == 0);
    owners[n++] = trp_d;
    {
      UINT64 one[1];

      put_le32(map + 0u, (UINT32)direct[0]);
      put_le32(map + 4u, (UINT32)direct[1]);
      put_le32(map + 12u * 4u, (UINT32)single);
      put_le32(map + 13u * 4u, (UINT32)dbl);
      put_le32(map + 14u * 4u, (UINT32)trp);
      one[0] = trp_c;
      put_ptr_block(&fs, trp_b, one, 1u);
      one[0] = trp_d;
      put_ptr_block(&fs, trp_c, one, 1u);
      one[0] = trp_b;
      put_ptr_block(&fs, trp, one, 1u);
    }

    ino = ext4_creat(&fs, fs.root_ino, "bm.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, n * spb, 4096u) == 0);
    CHECK(n == 13u);
    CHECK(fs.free_blocks + n == blocks0);

    {
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
      CHECK(in.blocks == n * spb);
    }

    /* ---- reading through the map --------------------------------------
     * One data block per level of the tree, each filled with its own byte.
     * Logical block numbers follow the layout: direct pointers cover 0-11,
     * the single indirect tree starts at 12, the double one at 12 + n and the
     * triple at 12 + n + n*n. The file is sparse by construction - the triple
     * entry alone lives at logical block 62762 - which is the shape a classic
     * map exists for. */
    {
      UINT8  got[64];
      UINT64 data[7];
      UINT64 lblk[7];
      UINT64 size;
      UINT32 bs = fs.block_size;
      UINT32 tot = fs.block_size / 4u;
      UINT32 k;

      data[0] = direct[0];
      lblk[0] = 0u;
      data[1] = direct[1];
      lblk[1] = 1u;
      data[2] = single_d[0];
      lblk[2] = 12u;
      data[3] = single_d[1];
      lblk[3] = 13u;
      data[4] = dbl_d[0];
      lblk[4] = 12u + tot;
      data[5] = dbl_d[1];
      lblk[5] = 12u + tot + 1u;
      data[6] = trp_d;
      lblk[6] = 12u + tot + tot * tot;
      size = lblk[6] * bs + 100u;
      for (k = 0; k < 7u; k++) {
        memset(g_ibuf, (int)(0xA0u + k), bs);
        CHECK(ext4_blk_write(&fs, data[k], g_ibuf) == 0);
      }
      CHECK(set_block_map(&fs, ino, map, n * spb, size) == 0);

      /* One read per level, each landing inside its own block. */
      for (k = 0; k < 7u; k++) {
        memset(got, 0, sizeof(got));
        CHECK(ext4_read(&fs, ino, lblk[k] * bs + 5u, got, 16u) == 16);
        CHECK(got[0] == (UINT8)(0xA0u + k) && got[15] == (UINT8)(0xA0u + k));
      }
      /* Across a block boundary inside the single and double trees. */
      CHECK(ext4_read(&fs, ino, lblk[3] * bs - 5u, got, 10u) == 10);
      CHECK(got[0] == 0xA2u && got[4] == 0xA2u && got[5] == 0xA3u &&
            got[9] == 0xA3u);
      CHECK(ext4_read(&fs, ino, lblk[5] * bs - 5u, got, 10u) == 10);
      CHECK(got[0] == 0xA4u && got[4] == 0xA4u && got[5] == 0xA5u &&
            got[9] == 0xA5u);
      /* A hole in the direct range and one inside the double tree read as
       * zeros, not as an error. */
      memset(got, 0xEE, sizeof(got));
      CHECK(ext4_read(&fs, ino, 2u * bs + 40u, got, 16u) == 16);
      CHECK(got[0] == 0u && got[15] == 0u);
      memset(got, 0xEE, sizeof(got));
      CHECK(ext4_read(&fs, ino, (lblk[5] + 3u) * bs + 40u, got, 16u) == 16);
      CHECK(got[0] == 0u && got[15] == 0u);
      /* The tail stops 100 bytes into the triple block. */
      CHECK(ext4_read(&fs, ino, size - 1u, got, 4u) == 1);
      CHECK(got[0] == 0xA6u);
      CHECK(ext4_read(&fs, ino, size, got, 4u) == 0);

      /* ---- writing over a mapped block -------------------------------- */
      {
        ext4_inode_t before, after;
        UINT32       fb = fs.free_blocks;

        CHECK(ext4_inode_read(&fs, ino, &before) == 0);
        memset(g_ibuf, 0x5A, 20u);
        CHECK(ext4_write(&fs, ino, lblk[3] * bs + 10u, g_ibuf, 20u) == 20);
        memset(got, 0, sizeof(got));
        CHECK(ext4_read(&fs, ino, lblk[3] * bs + 8u, got, 24u) == 24);
        CHECK(got[0] == 0xA3u && got[1] == 0xA3u);
        CHECK(got[2] == 0x5Au && got[21] == 0x5Au);
        CHECK(got[22] == 0xA3u && got[23] == 0xA3u);
        CHECK(fs.free_blocks == fb);
        CHECK(ext4_inode_read(&fs, ino, &after) == 0);
        CHECK(after.blocks == before.blocks);
        CHECK(after.size == before.size);
        CHECK(get_le16(after.i_block) != 0xF30Au);
        CHECK(memcmp(after.i_block, before.i_block, 60) == 0);
      }

      /* ---- growing the map --------------------------------------------
       * A write past the last mapped block appends a block through the map
       * instead of failing: the twelve direct slots and the three trees are
       * all the room a classic inode has, and nothing here needs an extent
       * header. The bytes already in the file stay, the append reads back, and
       * the address past the triple tree is still refused whole. */
      {
        ext4_inode_t before, after;
        UINT32       spb = sectors_per_block(&fs);
        UINT32       fb;

        CHECK(ext4_inode_read(&fs, ino, &before) == 0);
        fb = fs.free_blocks;

        /* One write that starts inside the mapped triple data block and runs
         * past it: one data block, one entry in the level-1 pointer block whose
         * slot 1 was empty. */
        CHECK(ext4_write(&fs, ino, lblk[6] * bs + bs - 10u,
                         "0123456789ABCDEFGHIJ", 20u) == 20);
        CHECK(fs.free_blocks + 1u == fb);
        CHECK(ext4_inode_read(&fs, ino, &after) == 0);
        CHECK(after.blocks == before.blocks + spb);
        CHECK(after.size == lblk[6] * bs + bs + 10u);
        CHECK(ext4_read(&fs, ino, lblk[6] * bs + bs - 10u, got, 20u) == 20);
        CHECK(got[0] == '0' && got[9] == '9' && got[10] == 'A' && got[19] == 'J');
        CHECK(ext4_read(&fs, ino, lblk[6] * bs + 90u, got, 10u) == 10);
        CHECK(got[0] == 0xA6u && got[9] == 0xA6u);

        /* A direct slot that was a hole: one data block, no pointer block, and
         * the size does not move because the file already reaches past it. */
        {
          UINT32 fb2 = fs.free_blocks;

          CHECK(ext4_write(&fs, ino, 2u * bs + 7u, "hole", 4u) == 4);
          CHECK(fs.free_blocks + 1u == fb2);
          CHECK(ext4_read(&fs, ino, 2u * bs, got, 16u) == 16);
          CHECK(got[0] == 0u && got[7] == 'h' && got[10] == 'e');
          CHECK(ext4_inode_read(&fs, ino, &after) == 0);
          CHECK(after.size == lblk[6] * bs + bs + 10u);
        }

        /* The block past the triple indirect tree cannot be named: refused
         * without touching the map or the bitmap. */
        {
          UINT32       fb3 = fs.free_blocks;
          ext4_inode_t keep;
          UINT64       n = bs / 4u;
          UINT64       limit = 12u + n + n * n + n * n * n;

          CHECK(ext4_inode_read(&fs, ino, &keep) == 0);
          CHECK(ext4_write(&fs, ino, limit * bs, "X", 1u) == -1);
          CHECK(ext4_inode_read(&fs, ino, &after) == 0);
          CHECK(memcmp(after.i_block, keep.i_block, 60) == 0);
          CHECK(after.blocks == keep.blocks);
          CHECK(after.size == keep.size);
          CHECK(fs.free_blocks == fb3);
        }
      }
    }

    /* The map is walkable, so the name may go and every block comes back. */
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "bm.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "bm.txt") == 0u);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
    /* Nothing was freed twice: every block the fixture owned is allocatable
     * again, and freeing any of them by hand is now a second release. */
    for (i = 0; i < n; i++) {
      CHECK(ext4_free_block(&fs, owners[i]) == -1);
    }
    CHECK(fs.free_blocks == blocks0);
  }

  /* A zero pointer inside the mapped range is a hole, not an error: it reads
   * as zeros, the blocks on either side still read their own bytes, and a
   * write fills it by giving it a block of its own. */
  {
    UINT8  map[60];
    UINT64 a = 0;
    UINT64 c = 0;
    UINT32 ino;
    UINT32 spb = sectors_per_block(&fs);
    UINT32 bs = fs.block_size;
    UINT8  got[64];

    memset(map, 0, sizeof(map));
    CHECK(ext4_alloc_block(&fs, &a) == 0);
    CHECK(ext4_alloc_block(&fs, &c) == 0);
    put_le32(map + 0u, (UINT32)a);
    put_le32(map + 2u * 4u, (UINT32)c);
    ino = ext4_creat(&fs, fs.root_ino, "hole.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 2u * spb, 3u * bs) == 0);

    memset(g_ibuf, 0x77, bs);
    CHECK(ext4_blk_write(&fs, a, g_ibuf) == 0);
    memset(g_ibuf, 0x88, bs);
    CHECK(ext4_blk_write(&fs, c, g_ibuf) == 0);

    memset(got, 0xEE, sizeof(got));
    CHECK(ext4_read(&fs, ino, (UINT64)bs, got, sizeof(got)) ==
          (INT64)sizeof(got));
    for (i = 0; i < sizeof(got); i++) {
      if (got[i] != 0u) {
        break;
      }
    }
    CHECK(i == sizeof(got));
    CHECK(ext4_read(&fs, ino, (UINT64)2u * bs, got, 4u) == 4);
    CHECK(got[0] == 0x88u && got[3] == 0x88u);
    /* Filling the hole costs one block, moves no other byte and keeps the
     * size: the file already reached past the hole. */
    {
      UINT32       fb = fs.free_blocks;
      ext4_inode_t before, after;

      CHECK(ext4_inode_read(&fs, ino, &before) == 0);
      CHECK(ext4_write(&fs, ino, (UINT64)bs, "Z", 1u) == 1);
      CHECK(fs.free_blocks + 1u == fb);
      CHECK(ext4_read(&fs, ino, (UINT64)bs, got, 3u) == 3);
      CHECK(got[0] == 'Z' && got[1] == 0u && got[2] == 0u);
      CHECK(ext4_read(&fs, ino, (UINT64)bs - 1u, got, 3u) == 3);
      CHECK(got[0] == 0x77u && got[1] == 'Z');
      CHECK(ext4_read(&fs, ino, (UINT64)2u * bs - 1u, got, 2u) == 2);
      CHECK(got[0] == 0u && got[1] == 0x88u);
      CHECK(ext4_inode_read(&fs, ino, &after) == 0);
      CHECK(after.blocks == before.blocks + spb);
      CHECK(after.size == before.size);
    }

    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "hole.txt") == 0);
  }

  /* Growing a map that has no tree at all: the first block past the twelve
   * direct slots has to create the single indirect block before it can name a
   * data block, and a double indirect write creates two levels. A step that
   * runs out of space gives back everything it took, including the slot it
   * wrote in a parent that was already there. */
  {
    UINT8  map[60];
    UINT64 d0 = 0;
    UINT32 ino;
    UINT32 spb = sectors_per_block(&fs);
    UINT32 bs = fs.block_size;
    UINT32 n = fs.block_size / 4u;
    UINT32 fb;
    UINT8  got[32];

    memset(map, 0, sizeof(map));
    CHECK(ext4_alloc_block(&fs, &d0) == 0);
    put_le32(map, (UINT32)d0);
    ino = ext4_creat(&fs, fs.root_ino, "grow.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 1u * spb, bs) == 0);
    fb = fs.free_blocks;

    /* Logical block 12: one indirect block plus one data block. */
    CHECK(ext4_write(&fs, ino, 12u * (UINT64)bs + 3u, "single", 6u) == 6);
    CHECK(fs.free_blocks + 2u == fb);
    CHECK(ext4_read(&fs, ino, 12u * (UINT64)bs, got, 9u) == 9);
    CHECK(got[3] == 's' && got[8] == 'e');
    {
      ext4_inode_t in;
      UINT8        ib[EXT4_BLOCK_MAX];
      UINT64       ptr;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 3u * spb); /* direct + indirect + data */
      CHECK(in.size == 12u * (UINT64)bs + 9u);
      ptr = get_le32(in.i_block + 12u * 4u);
      CHECK(ptr != 0u);
      CHECK(ext4_blk_read(&fs, ptr, ib) == 0);
      CHECK(get_le32(ib + 0u) != 0u); /* slot 0 names the data block */
      CHECK(get_le32(ib + 4u) == 0u); /* the rest of the block is zero */
      CHECK(get_le32(ib + (bs - 4u)) == 0u);
    }

    /* Logical block 12 + n: the double indirect root, one middle block and the
     * data block all have to appear. */
    {
      UINT32 fb2 = fs.free_blocks;
      UINT64 lblk = 12u + n;

      CHECK(ext4_write(&fs, ino, lblk * (UINT64)bs, "double", 6u) == 6);
      CHECK(fs.free_blocks + 3u == fb2);
      CHECK(ext4_read(&fs, ino, lblk * (UINT64)bs, got, 6u) == 6);
      CHECK(memcmp(got, "double", 6) == 0);
      CHECK(ext4_read(&fs, ino, 12u * (UINT64)bs + 3u, got, 6u) == 6);
      CHECK(memcmp(got, "single", 6) == 0);
    }

    /* With one block left, a write that needs two (a middle block and its data
     * block) fails whole: the middle block is released and the slot it took in
     * the level-1 block above is zero again. */
    {
      static UINT64 held[4096];
      UINT32        nheld = 0;
      int           drained = 0;
      ext4_inode_t  before, after;

      while (nheld < 4096u && ext4_alloc_block(&fs, &held[nheld]) == 0) {
        nheld++;
      }
      drained = (fs.free_blocks == 0u && nheld < 4096u) ? 1 : 0;
      CHECK(drained == 1);
      CHECK(ext4_free_block(&fs, held[--nheld]) == 0);
      CHECK(fs.free_blocks == 1u);

      CHECK(ext4_inode_read(&fs, ino, &before) == 0);
      CHECK(ext4_write(&fs, ino, (12u + n + n) * (UINT64)bs, "z", 1u) == -1);
      CHECK(fs.free_blocks == 1u);
      CHECK(ext4_inode_read(&fs, ino, &after) == 0);
      CHECK(memcmp(after.i_block, before.i_block, 60) == 0);
      CHECK(after.blocks == before.blocks);
      CHECK(after.size == before.size);
      {
        UINT8  ib[EXT4_BLOCK_MAX];
        UINT64 l1 = get_le32(after.i_block + 13u * 4u);
        int    slot_clear = 0;

        CHECK(l1 != 0u);
        CHECK(ext4_blk_read(&fs, l1, ib) == 0);
        /* slot 0 was the middle block of the double range, slot 1 was the one
         * the failed write created and has to be gone again. */
        slot_clear = (get_le32(ib + 0u) != 0u && get_le32(ib + 4u) == 0u) ? 1 : 0;
        CHECK(slot_clear == 1);
      }
      drained = 0;
      for (i = 0; i < nheld; i++) {
        if (ext4_free_block(&fs, held[i]) != 0) {
          drained = -1;
        }
      }
      CHECK(drained == 0);
    }

    /* Past the triple tree nothing can be named: refused without a change. */
    {
      UINT64       limit = 12u + n + (UINT64)n * n + (UINT64)n * n * n;
      UINT32       fb3 = fs.free_blocks;
      ext4_inode_t keep, after;

      CHECK(ext4_inode_read(&fs, ino, &keep) == 0);
      CHECK(ext4_write(&fs, ino, limit * (UINT64)bs, "X", 1u) == -1);
      CHECK(fs.free_blocks == fb3);
      CHECK(ext4_inode_read(&fs, ino, &after) == 0);
      CHECK(memcmp(after.i_block, keep.i_block, 60) == 0);
      CHECK(after.blocks == keep.blocks);
      CHECK(after.size == keep.size);
    }

    /* Every block the growth added - direct, both trees and both data blocks -
     * comes back when the name goes. */
    {
      UINT32 fb4 = fs.free_blocks;
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 6u * spb);
      CHECK(ext4_inode_can_free(&fs, ino) == 1);
      CHECK(ext4_unlink(&fs, fs.root_ino, "grow.txt") == 0);
      CHECK(fs.free_blocks == fb4 + 6u);
    }
  }

  /* A pointer outside the volume is corrupt: refuse before clearing any bit,
   * and leave the name so the file is still visible to a repair tool. */
  {
    UINT8  map[60];
    UINT64 blk = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;
    UINT32 spb = sectors_per_block(&fs);

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    put_le32(map, (UINT32)blk);
    /* A second pointer that cannot exist on this volume. */
    put_le32(map + 4u, (UINT32)(fs.blocks_count + 16u));
    ino = ext4_creat(&fs, fs.root_ino, "bad.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 2u * spb, 2048u) == 0);

    CHECK(ext4_inode_can_free(&fs, ino) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "bad.txt") == -1);
    CHECK(ext4_lookup(&fs, fs.root_ino, "bad.txt") == ino);
    CHECK(fs.free_blocks == blocks0 - 1u);
    /* The refused unlink freed no inode either: only creat took one. */
    CHECK(fs.free_inodes == inodes0 - 1u);
    CHECK(ext4_inode_truncate(&fs, ino) == -1);
    {
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK(in.blocks == 2u * spb);
      CHECK(in.size == 2048u);
    }
    CHECK(fs.free_blocks == blocks0 - 1u);
  }

  /* A map that names the same block twice names more blocks than i_blocks
   * claims; freeing both copies would hand the block to two owners. */
  {
    UINT8  map[60];
    UINT64 blk = 0;
    UINT32 ino;
    UINT32 blocks0;
    UINT32 spb = sectors_per_block(&fs);

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    CHECK(ext4_alloc_block(&fs, &blk) == 0);
    put_le32(map, (UINT32)blk);
    put_le32(map + 4u, (UINT32)blk);

    ino = ext4_creat(&fs, fs.root_ino, "dup.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 1u * spb, 1024u) == 0);

    CHECK(ext4_inode_can_free(&fs, ino) == 0);
    CHECK(ext4_unlink(&fs, fs.root_ino, "dup.txt") == -1);
    CHECK(ext4_lookup(&fs, fs.root_ino, "dup.txt") == ino);
    CHECK(fs.free_blocks == blocks0 - 1u);
  }

  /* The refused files above still own one block each; drop the pointers so the
   * cleanup below leaves the volume as it found it, and check that a map with
   * nothing in it deletes without touching the bitmap. */
  {
    UINT8  map[60];
    UINT32 ino;
    UINT32 blocks0;
    UINT32 inodes0;

    memset(map, 0, sizeof(map));
    blocks0 = fs.free_blocks;
    inodes0 = fs.free_inodes;
    ino = ext4_creat(&fs, fs.root_ino, "empty.txt");
    CHECK(ino != 0u);
    CHECK(set_block_map(&fs, ino, map, 0u, 0u) == 0);
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "empty.txt") == 0);
    CHECK(ext4_lookup(&fs, fs.root_ino, "empty.txt") == 0u);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  /* Regression guard: a normal extent file still returns every block. */
  {
    UINT32 blocks0 = fs.free_blocks;
    UINT32 inodes0 = fs.free_inodes;
    UINT32 ino;

    for (i = 0; i < sizeof(pattern); i++) {
      pattern[i] = (UINT8)(i * 5u + 1u);
    }
    ino = ext4_creat(&fs, fs.root_ino, "ok.txt");
    CHECK(ino != 0u);
    CHECK(ext4_write(&fs, ino, 0u, pattern, sizeof(pattern)) ==
          (int)sizeof(pattern));
    CHECK(fs.free_blocks < blocks0);
    CHECK(ext4_inode_can_free(&fs, ino) == 1);
    CHECK(ext4_unlink(&fs, fs.root_ino, "ok.txt") == 0);
    CHECK(fs.free_blocks == blocks0);
    CHECK(fs.free_inodes == inodes0);
  }

  /* A volume without the extents feature: ext2/ext3, and ext4 made with
   * -O ^extent. Every inode there is a classic block map, so creating a file
   * must not write an extent header or set the extents flag - and a directory
   * that has to grow must grow through pointers. Growing it through
   * ext4_add_extent() put a header over the direct slots and every entry the
   * directory held, "." and ".." included, became unreachable. The feature bit
   * is what decides, so the case is reached by clearing it. */
  {
    UINT32 blocks0 = fs.free_blocks;
    UINT32 inodes0 = fs.free_inodes;
    UINT32 bs = fs.block_size;
    UINT32 ino;
    UINT8  data[3000];
    UINT8  got[64];

    fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;

    ino = ext4_creat(&fs, fs.root_ino, "legacy.txt");
    CHECK(ino != 0u);
    {
      ext4_inode_t in;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
      CHECK(get_le16(in.i_block) != 0xF30Au);
    }
    for (i = 0; i < sizeof(data); i++) {
      data[i] = (UINT8)(i * 7u + 3u);
    }
    CHECK(ext4_write(&fs, ino, 0u, data, sizeof(data)) == (int)sizeof(data));
    {
      ext4_inode_t in;
      UINT32       want = ((UINT32)sizeof(data) + bs - 1u) / bs;

      CHECK(ext4_inode_read(&fs, ino, &in) == 0);
      CHECK((in.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
      CHECK(get_le16(in.i_block) != 0xF30Au);
      CHECK(in.size == sizeof(data));
      CHECK(in.blocks == want * (bs / 512u));
    }
    CHECK(ext4_read(&fs, ino, 0u, got, sizeof(got)) == (INT64)sizeof(got));
    CHECK(memcmp(got, data, sizeof(got)) == 0);
    CHECK(ext4_read(&fs, ino, sizeof(data) - 8u, got, 8u) == 8);
    CHECK(memcmp(got, data + sizeof(data) - 8u, 8u) == 0);

    /* A directory on such a volume, filled until it needs a second block. */
    {
      UINT32 din = ext4_mkdir(&fs, fs.root_ino, "olddir");
      char   name[32];
      UINT32 first = 0u;
      UINT32 k;
      int    all = 1;

      CHECK(din != 0u);
      {
        ext4_inode_t d;

        CHECK(ext4_inode_read(&fs, din, &d) == 0);
        CHECK((d.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
        CHECK(get_le16(d.i_block) != 0xF30Au);
        CHECK(get_le32(d.i_block) != 0u);
      }
      /* Shape the directory the way an ext2/ext3 volume stores it: one direct
       * pointer and no extent tree, which is what a directory made by ext2 and
       * then grown here looked like. The growth path has to keep it a block
       * map; hanging an extent tree off it replaced the direct pointers, and
       * every entry in the first block - "." and ".." included - went with
       * them. */
      {
        ext4_inode_t d;
        UINT64       phys;

        CHECK(ext4_inode_read(&fs, din, &d) == 0);
        if (get_le16(d.i_block) == 0xF30Au) {
          phys = ((UINT64)get_le16(d.i_block + 18) << 32) |
                 get_le32(d.i_block + 20);
        } else {
          phys = get_le32(d.i_block);
        }
        CHECK(phys != 0u);
        memset(d.i_block, 0, sizeof(d.i_block));
        put_le32(d.i_block, (UINT32)phys);
        d.flags &= ~EXT4_INODE_FLAG_EXTENTS;
        CHECK(ext4_inode_write(&fs, din, &d) == 0);
      }
      for (k = 0; k < 200u; k++) {
        UINT32 c;

        snprintf(name, sizeof(name), "f%03u_%s.txt", k,
                 "abcdefghijklmnop");
        c = ext4_creat(&fs, din, name);
        if (c == 0u) {
          all = 0;
        } else if (k == 0u) {
          first = c;
        }
      }
      CHECK(all == 1);
      {
        ext4_inode_t d;

        CHECK(ext4_inode_read(&fs, din, &d) == 0);
        CHECK(d.size > (UINT64)bs);          /* it did have to grow */
        CHECK(get_le16(d.i_block) != 0xF30Au);
      }
      /* The entries that lived in the first block are still reachable. */
      CHECK(first != 0u);
      CHECK(ext4_lookup(&fs, din, "f000_abcdefghijklmnop.txt") == first);
      g_seen = 0u;
      CHECK(ext4_readdir(&fs, din, list_cb, NULL) == 0);
      CHECK(g_seen >= 202u); /* "." and ".." plus the two hundred files */
      /* ... and the first block still holds "." and "..". */
      CHECK(ext4_lookup(&fs, din, ".") == din);
      CHECK(ext4_lookup(&fs, din, "..") == fs.root_ino);

      /* Take it apart again: the grown block map must give every block back. */
      {
        int ok = 1;

        for (k = 0; k < 200u; k++) {
          snprintf(name, sizeof(name), "f%03u_%s.txt", k,
                   "abcdefghijklmnop");
          if (ext4_unlink(&fs, din, name) != 0) {
            ok = 0;
          }
        }
        CHECK(ok == 1);
      }
      CHECK(ext4_unlink(&fs, fs.root_ino, "olddir") == 0);
      {
        ext4_inode_t lb;

        CHECK(ext4_inode_read(&fs, ino, &lb) == 0);
        CHECK(lb.blocks == bs / 512u);
        CHECK(lb.size == sizeof(data));
      }
      CHECK(ext4_inode_can_free(&fs, ino) == 1);
      CHECK(ext4_unlink(&fs, fs.root_ino, "legacy.txt") == 0);
      CHECK(ext4_lookup(&fs, fs.root_ino, "legacy.txt") == 0u);
      CHECK(fs.free_blocks == blocks0);
      CHECK(fs.free_inodes == inodes0);
    }
  }

  CHECK(ext4_readdir(&fs, fs.root_ino, list_cb, NULL) == 0);
  CHECK(g_seen >= 2u);
  CHECK(ext4_sync(&fs) == 0);
  ext4_unmount(&fs);
  free(g_img);

  printf("ext4 blockmap selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
