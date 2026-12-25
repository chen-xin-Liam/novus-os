/**
 * Novus OS - ext4 truncate when the allocator refuses a block (host).
 *
 * ext4_inode_truncate() clears the inode and then walks the extent tree,
 * handing every data block, leaf and index block to ext4_free_block(). The
 * walk used to ignore what ext4_free_block() answered: a block whose bitmap
 * write failed - or a bit the allocator refused - stayed marked used with
 * nothing pointing at it, and truncate still returned 0 as if the whole file
 * had been released. On an 8 MiB system volume every such silent leak is
 * space no file can ever use again.
 *
 * The contract here:
 *   - a refused release is reported: the walk keeps going so the other blocks
 *     of the same tree are still handed back, and ext4_inode_truncate()
 *     returns -1 instead of 0;
 *   - the tree blocks (extent leaf) follow the same rule as the data blocks,
 *     at depth 0 and depth 1;
 *   - the refused block really is still allocated (a fresh file cannot be
 *     given it), and the free count survives a remount.
 *
 * Fault injection is keyed on the flex group's block bitmap write whose bit
 * for one chosen block is being cleared, so it hits exactly that release and
 * no other metadata write (inode clear, group descriptor, superblock).
 *
 * Usage: ext4-trunc-free-fail-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u

static UINT8   *g_medium;
static UINT64   g_sectors;
static blkdev_t g_dev;
static UINT32   checks, failures;
static UINT32   g_bs;

static UINT64 g_fail_bmap_blk;
static UINT32 g_fail_bit;
static UINT32 g_armed;
static UINT32 g_injected;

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

static int med_read(void *ctx, UINT64 sector, UINTN count, void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  memcpy(buf, g_medium + sector * 512u, (size_t)count * 512u);
  return 0;
}

static int med_write(void *ctx, UINT64 sector, UINTN count, const void *buf) {
  (void)ctx;
  if (count == 0u || sector + count > g_sectors) {
    return -1;
  }
  if (g_armed != 0u && g_bs != 0u &&
      sector == g_fail_bmap_blk * (UINT64)(g_bs / 512u) &&
      (UINT64)count * 512u == (UINT64)g_bs) {
    const UINT8 *b = (const UINT8 *)buf;

    /* Only the write that clears this block's bit is refused. */
    if ((b[g_fail_bit / 8u] & (UINT8)(1u << (g_fail_bit % 8u))) == 0u) {
      g_armed = 0u;
      g_injected++;
      return -1;
    }
  }
  memcpy(g_medium + sector * 512u, buf, (size_t)count * 512u);
  return 0;
}

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  return med_read(dev->ctx, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  return med_write(dev->ctx, sector, count, buf);
}

/* ------------------------------------------------------------------ */

static void fill_pattern(UINT8 *buf, UINT32 len, UINT32 salt) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    buf[i] = (UINT8)((((i ^ (i >> 8) ^ (i >> 16)) * 31u + 7u + salt) & 0xFFu));
  }
}

/* Arrange for the next bitmap write that clears `blk`'s bit to fail. */
static int arm_free_fault(ext4_fs_t *fs, UINT64 blk) {
  UINT32 g;
  UINT32 flex;
  UINT64 base;
  UINT64 bit;

  if (blk < fs->first_data_block || blk >= fs->blocks_count) {
    return -1;
  }
  g = (UINT32)((blk - fs->first_data_block) / fs->blocks_per_group);
  flex = ext4_flex_leader(fs, g);
  if (flex >= fs->group_count) {
    return -1;
  }
  base = (UINT64)flex * fs->blocks_per_group + fs->first_data_block;
  if (blk < base) {
    return -1;
  }
  bit = blk - base;
  if (bit >= (UINT64)fs->block_size * 8u) {
    return -1;
  }
  g_fail_bmap_blk = fs->groups[flex].block_bitmap;
  g_fail_bit = (UINT32)bit;
  g_armed = 1u;
  g_injected = 0u;
  return 0;
}

static UINT64 inode_extent_start(const ext4_inode_t *in, UINT32 idx) {
  const UINT8 *e = in->i_block + 12u + idx * 12u;

  return ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);
}

static UINT32 inode_extent_len(const ext4_inode_t *in, UINT32 idx) {
  const UINT8 *e = in->i_block + 12u + idx * 12u;
  UINT32 len = ext4_rd16(e + 4);

  if (len > 32768u) {
    len &= 0x7FFFu;
  }
  return len;
}

static UINT64 inode_leaf_block(const ext4_inode_t *in) {
  const UINT8 *e = in->i_block + 12u;

  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

/* Write n single-block extents at logical blocks 0,2,...,2(n-1) so they
 * cannot merge. n=3 stays at depth 0 (root holds 4); n=6 grows a depth-1
 * leaf. Returns 0 on success. */
static int scatter_blocks(ext4_fs_t *fs, UINT32 ino, UINT32 bs, UINT32 n) {
  UINT8 buf[4096];
  UINT32 i;

  for (i = 0u; i < n; i++) {
    fill_pattern(buf, bs, i + 1u);
    if (ext4_write(fs, ino, (UINT64)(i * 2u) * bs, buf, bs) != (INT64)bs) {
      return -1;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  static UINT8 buf[4096];
  ext4_fs_t fs;
  UINT32    bs;
  UINT32    free_base;
  UINT32    carried = 0u;
  UINT32    ino;
  INT64     rc;
  int       detect = 1;

  if (argc > 1 && strcmp(argv[1], "--nocsum") == 0) {
    detect = 0;
  }

  g_sectors = VOL_BYTES / 512u;
  g_medium = (UINT8 *)calloc(1, VOL_BYTES);
  if (g_medium == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.name = "med";
  g_dev.sector_count = g_sectors;
  g_dev.block_size = 512u;
  g_dev.read = med_read;
  g_dev.write = med_write;

  memset(&fs, 0, sizeof(fs));
  CHECK(ext4_format(&fs, &g_dev, VOL_BYTES) == 0);
  CHECK(ext4_mount(&fs, &g_dev) == 0);
  if (detect != 0) {
    ext4_unmount(&fs);
    CHECK(fixture_stamp_volume(g_medium) == 0);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
  }
  CHECK((fs.metadata_csum != 0u) == (UINT8)detect);
  bs = (UINT32)fs.block_size;
  g_bs = bs;
  CHECK(bs <= 4096u);
  free_base = fs.free_blocks;
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, free %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)free_base);

  /* ---- case 1: depth-0 tree, first data block refused ------------------- */
  {
    ext4_inode_t in;
    UINT64       victim;
    UINT32       free_full;
    UINT32       after;
    UINT32       leaked_free;

    ino = ext4_creat(&fs, ROOT_INO, "f0");
    CHECK(ino != 0u);
    CHECK(scatter_blocks(&fs, ino, bs, 3u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 0u); /* depth 0 */
    CHECK(ext4_rd16(in.i_block + 2) == 3u);
    CHECK(inode_extent_len(&in, 0u) == 1u);
    victim = inode_extent_start(&in, 0u);
    free_full = fs.free_blocks;
    CHECK(free_full == free_base - 3u);

    CHECK(arm_free_fault(&fs, victim) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 1 (depth 0 data): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    after = fs.free_blocks;
    CHECK(after == free_full + 2u); /* the other two extents were still freed */
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u);
    CHECK(in.blocks == 0u);
    /* "No blocks" on an inode that carries the extents flag is a well-formed,
     * zero-entry extent header - a wiped i_block under that flag is what
     * e2fsck calls a corrupt extent header. */
    CHECK(ext4_rd16(in.i_block) == 0xF30Au);
    CHECK(ext4_rd16(in.i_block + 2) == 0u);
    CHECK(ext4_rd16(in.i_block + 6) == 0u);
    leaked_free = after;

    /* The refused block is still allocated: a fresh three-block file gets
     * other blocks, and its release lands the count where it should be. */
    {
      UINT32 ino2 = ext4_creat(&fs, ROOT_INO, "g0");
      UINT32 k;

      CHECK(ino2 != 0u);
      for (k = 0u; k < 3u; k++) {
        fill_pattern(buf, bs, 0x40u + k);
        CHECK(ext4_write(&fs, ino2, (UINT64)k * bs, buf, bs) == (INT64)bs);
      }
      CHECK(fs.free_blocks == leaked_free - 3u);
      memset(&in, 0, sizeof(in));
      CHECK(ext4_inode_read(&fs, ino2, &in) == 0);
      CHECK(ext4_rd16(in.i_block + 6) == 0u);
      {
        UINT32 entries = ext4_rd16(in.i_block + 2);
        UINT32 got = 0u;
        UINT32 e;

        for (e = 0u; e < entries && e < 4u; e++) {
          UINT64 s = inode_extent_start(&in, e);
          UINT32 l = inode_extent_len(&in, e);

          got += l;
          CHECK(!(victim >= s && victim < s + (UINT64)l));
        }
        CHECK(got == 3u);
      }
      CHECK(ext4_unlink(&fs, ROOT_INO, "g0") == 0);
      CHECK(fs.free_blocks == leaked_free);
    }

    /* Accounting survives a remount: the leak is real on the medium, and the
     * name's inode is cleared. */
    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    CHECK(fs.free_blocks == leaked_free);
    CHECK(ext4_lookup(&fs, ROOT_INO, "f0") == ino);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);
    CHECK(ext4_unlink(&fs, ROOT_INO, "f0") == 0);
    CHECK(fs.free_blocks == leaked_free);
    carried = 1u; /* one block leaked for good in this case */
  }

  /* ---- case 2: depth-1 leaf refused ------------------------------------ */
  {
    ext4_inode_t in;
    UINT64       leaf;
    UINT32       free_full;
    UINT32       leaked_free;

    ino = ext4_creat(&fs, ROOT_INO, "f1");
    CHECK(ino != 0u);
    CHECK(scatter_blocks(&fs, ino, bs, 6u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 1u); /* depth 1: root -> leaf */
    leaf = inode_leaf_block(&in);
    free_full = fs.free_blocks;
    CHECK(free_full == free_base - carried - 7u); /* six data + leaf + leak */

    CHECK(arm_free_fault(&fs, leaf) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 2 (depth 1 leaf): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    leaked_free = fs.free_blocks;
    CHECK(leaked_free == free_full + 6u); /* every data block went back */
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(in.size == 0u && in.blocks == 0u);

    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    CHECK(fs.free_blocks == leaked_free);
    CHECK(ext4_unlink(&fs, ROOT_INO, "f1") == 0);
    CHECK(fs.free_blocks == leaked_free);
    carried = 2u; /* the leaf block leaked here too */
  }

  /* ---- case 3: depth-1 leaf, one data block inside it refused ----------- */
  {
    ext4_inode_t  in;
    UINT8        *leafbuf;
    UINT64        leaf;
    UINT64        victim;
    UINT32        free_full;
    UINT32        leaked_free;

    ino = ext4_creat(&fs, ROOT_INO, "f2");
    CHECK(ino != 0u);
    CHECK(scatter_blocks(&fs, ino, bs, 6u) == 0);
    memset(&in, 0, sizeof(in));
    CHECK(ext4_inode_read(&fs, ino, &in) == 0);
    CHECK(ext4_rd16(in.i_block + 6) == 1u);
    leaf = inode_leaf_block(&in);

    /* First extent's first block, read from the leaf on the medium. */
    leafbuf = (UINT8 *)kmalloc(bs);
    CHECK(leafbuf != NULL);
    if (leafbuf != NULL) {
      const UINT8 *e;

      CHECK(ext4_blk_read(&fs, leaf, leafbuf) == 0);
      e = leafbuf + 12u;
      victim = ((UINT64)ext4_rd16(e + 6) << 32) | ext4_rd32(e + 8);
    } else {
      victim = 0;
    }
    kfree(leafbuf);

    free_full = fs.free_blocks;
    CHECK(free_full == free_base - carried - 7u);
    CHECK(arm_free_fault(&fs, victim) == 0);
    rc = ext4_inode_truncate(&fs, ino);
    fprintf(stderr, "case 3 (depth 1 data): rc %lld, injected %u, free %u -> %u\n",
            (long long)rc, (unsigned)g_injected, (unsigned)free_full,
            (unsigned)fs.free_blocks);
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    leaked_free = fs.free_blocks;
    CHECK(leaked_free == free_full + 6u); /* 5 data + leaf freed, 1 data leaked */

    ext4_unmount(&fs);
    memset(&fs, 0, sizeof(fs));
    CHECK(ext4_mount(&fs, &g_dev) == 0);
    CHECK(fs.free_blocks == leaked_free);
    CHECK(ext4_unlink(&fs, ROOT_INO, "f2") == 0);
    CHECK(fs.free_blocks == leaked_free);
    CHECK(ext4_lookup(&fs, ROOT_INO, "f0") == 0u);
    CHECK(ext4_lookup(&fs, ROOT_INO, "f1") == 0u);
    CHECK(ext4_lookup(&fs, ROOT_INO, "f2") == 0u);
  }

  fprintf(stderr, "[EXT4-TRUNCFREEFAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  return failures == 0u ? 0 : 1;
}
