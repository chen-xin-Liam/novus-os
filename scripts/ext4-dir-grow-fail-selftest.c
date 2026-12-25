/**
 * Novus OS - ext4 directory growth whose inode write fails (host).
 *
 * dir_add_entry() appends a fresh block to a directory, publishes it in the
 * map (ext4_add_extent() inserts it into a leaf rewritten in place, promotes
 * the inode's own depth-0 node to a fresh leaf, or splits a full leaf;
 * blockmap_link() fills in pointer blocks) and only then writes the inode that
 * grows i_size and i_blocks over it. The inode write was the one step whose
 * failure was not answered for: the call returned -1 while the bitmap still
 * charged the new block - and any fresh leaf / indirect block the map built -
 * and the tree on the medium already named it. A full directory on an 8 MiB
 * system volume leaked a block on every failed create, and a promoted or split
 * leaf could be left unreferenced for good.
 *
 * The contract this test holds the driver to: when the inode write fails the
 * create reports failure (0), the directory inode on the medium is unchanged,
 * the free-block count is exactly what it was before the call, a leaf block
 * rewritten in place holds its old bytes again, and a retry with a healthy
 * medium succeeds and costs exactly the blocks it should. Checked across:
 *
 *   case A: extents, depth 0 in the inode (growth to 2 blocks)
 *   case B: extents, depth-0 promotion (growth to 5 blocks: fresh leaf)
 *   case C: extents, depth-1 leaf rewritten in place (growth to 6 blocks)
 *   case D: block map, direct slot (growth to 2 blocks)
 *   case E: block map, first indirect level (growth to 13 blocks)
 *
 * Fault injection keys on the inode-table block write that carries the
 * directory inode with the new i_size, so the bitmap, data block, leaf and
 * pointer writes just before it land and only the commit point fails.
 *
 * Usage: ext4-dir-grow-fail-selftest [--nocsum]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "novus/block.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"
#include "ext4-csum-fixture.h"

#define VOL_BYTES (8u * 1024u * 1024u)
#define ROOT_INO  2u
#define NAME_LEN  245u
#define REC_LEN   256u

static UINT8  *g_medium;
static UINT64  g_sectors;
static blkdev_t g_dev;
static UINT32  checks, failures;

static UINT64 g_fail_sector;
static UINT32 g_fail_bytes;
static UINT32 g_fail_off;
static UINT32 g_fail_size;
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
  if (g_armed != 0u && sector == g_fail_sector &&
      (UINT64)count * 512u == (UINT64)g_fail_bytes &&
      ext4_rd32((const UINT8 *)buf + g_fail_off + 4u) == g_fail_size) {
    /* The device did not store the block and said so. Disarm so the rollback
     * writes that follow land. */
    g_armed = 0u;
    g_injected++;
    return -1;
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

static UINT64 idx_block(const UINT8 *e) {
  return ((UINT64)ext4_rd16(e + 8) << 32) | ext4_rd32(e + 4);
}

static void make_name(char *buf, UINT32 idx) {
  UINT32 i;
  UINT32 v = idx;

  for (i = 0u; i < NAME_LEN; i++) {
    buf[i] = (char)('a' + (char)((idx + i) % 26u));
  }
  buf[0] = 'n';
  for (i = 0u; i < 8u; i++) {
    buf[1u + i] = (char)('0' + (char)(v % 10u));
    v /= 10u;
  }
  buf[9] = '_';
  buf[NAME_LEN] = '\0';
}

/* Arm the fault on the write of the inode-table block that holds `ino`, when
 * the inode slot carries i_size_lo == expected_size. */
static void arm_dir_inode(ext4_fs_t *fs, UINT32 ino, UINT32 expected_size,
                          UINT32 bs) {
  UINT64 blk = ext4_inode_block(fs, ino);
  UINT32 within = (UINT32)((((UINT64)(ino - 1u) % fs->inodes_per_group) *
                            fs->inode_size) % bs);

  g_fail_sector = blk * (UINT64)(bs / 512u);
  g_fail_bytes = bs;
  g_fail_off = within;
  g_fail_size = expected_size;
  g_armed = 1u;
  g_injected = 0u;
}

static int remount(ext4_fs_t *fs) {
  ext4_unmount(fs);
  memset(fs, 0, sizeof(*fs));
  return ext4_mount(fs, &g_dev);
}

static int fill_names(ext4_fs_t *fs, UINT32 dir, UINT32 from, UINT32 to) {
  char name[NAME_LEN + 1u];
  UINT32 idx;

  for (idx = from; idx <= to; idx++) {
    make_name(name, idx);
    if (ext4_creat(fs, dir, name) == 0u) {
      fprintf(stderr, "fill failed at name %u\n", (unsigned)idx);
      return -1;
    }
  }
  return 0;
}

static int inode_snapshot(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *in) {
  memset(in, 0, sizeof(*in));
  return ext4_inode_read(fs, ino, in);
}

int main(int argc, char **argv) {
  ext4_fs_t fs;
  ext4_inode_t din;
  UINT32    bs, room, cap0, cap_other;
  UINT32    dir, free_before, idx;
  char      name[NAME_LEN + 1u];
  UINT8    *leaf_snap = NULL;
  UINT8    *cur = NULL;
  UINT64    leaf_blk;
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
  room = bs - (fs.metadata_csum != 0u ? EXT4_DIR_TAIL_SIZE : 0u);
  cap0 = (room - 24u) / REC_LEN;      /* "." + ".." take the first 24 bytes */
  cap_other = room / REC_LEN;         /* a grown block holds only names */
  fprintf(stderr, "mounted: %u byte blocks, metadata_csum %u, room %u, "
                  "cap0 %u, cap_other %u\n",
          (unsigned)bs, (unsigned)fs.metadata_csum, (unsigned)room,
          (unsigned)cap0, (unsigned)cap_other);
  leaf_snap = (UINT8 *)calloc(1, bs);
  cur = (UINT8 *)calloc(1, bs);
  if (leaf_snap == NULL || cur == NULL) {
    fprintf(stderr, "oom\n");
    return 2;
  }

  /* ======================= extents volume ============================= */
  dir = ext4_mkdir(&fs, ROOT_INO, "d");
  CHECK(dir != 0u);
  CHECK(inode_snapshot(&fs, dir, &din) == 0);
  CHECK(din.size == bs);
  CHECK(ext4_rd16(din.i_block) == EXT4_EXTENT_MAGIC);
  CHECK(ext4_rd16(din.i_block + 6) == 0u);

  /* ---- case A: depth 0 in the inode, growth to 2 blocks --------------- */
  CHECK(fill_names(&fs, dir, 1u, cap0) == 0);
  CHECK(inode_snapshot(&fs, dir, &din) == 0);
  CHECK(din.size == bs);
  CHECK(ext4_rd16(din.i_block + 2) == 1u);
  free_before = fs.free_blocks;
  idx = cap0 + 1u;                    /* the name that needs block 1 */
  make_name(name, idx);
  arm_dir_inode(&fs, dir, 2u * bs, bs);
  CHECK(ext4_creat(&fs, dir, name) == 0u);
  CHECK(g_injected == 1u);
  CHECK(inode_snapshot(&fs, dir, &din) == 0);
  fprintf(stderr, "case A: injected %u, free %u->%u, size %llu, blocks %u\n",
          (unsigned)g_injected, (unsigned)free_before, (unsigned)fs.free_blocks,
          (unsigned long long)din.size, (unsigned)din.blocks);
  CHECK(fs.free_blocks == free_before);
  CHECK(din.size == bs);
  CHECK(din.blocks == bs / 512u);
  CHECK(ext4_rd16(din.i_block + 2) == 1u);
  CHECK(remount(&fs) == 0);
  CHECK(fs.free_blocks == free_before);
  CHECK(inode_snapshot(&fs, dir, &din) == 0);
  CHECK(din.size == bs);
  CHECK(ext4_lookup(&fs, dir, name) == 0u);
  CHECK(ext4_creat(&fs, dir, name) != 0u);
  CHECK(fs.free_blocks == free_before - 1u);
  CHECK(inode_snapshot(&fs, dir, &din) == 0);
  CHECK(din.size == 2u * bs);
  CHECK(din.blocks == 2u * (bs / 512u));
  CHECK(ext4_rd16(din.i_block + 6) == 0u);
  CHECK(ext4_rd16(din.i_block + 2) == 2u);

  /* ---- case B: depth-0 promotion, growth to 5 blocks (fresh leaf) ----- */
  {
    UINT32 need = cap0 + 3u * cap_other; /* names before growth to 5 blocks */

    if (fill_names(&fs, dir, idx + 1u, need) != 0) {
      CHECK(0 && "fill to block 4 failed");
    }
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    CHECK(din.size == 4u * bs);
    CHECK(din.blocks == 4u * (bs / 512u));
    CHECK(ext4_rd16(din.i_block + 6) == 0u);
    CHECK(ext4_rd16(din.i_block + 2) == 4u);
    free_before = fs.free_blocks;
    idx = need + 1u;                  /* growth to 5 blocks: promotes */
    make_name(name, idx);
    arm_dir_inode(&fs, dir, 5u * bs, bs);
    CHECK(ext4_creat(&fs, dir, name) == 0u);
    CHECK(g_injected == 1u);
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    fprintf(stderr, "case B: injected %u, free %u->%u, size %llu, blocks %u, "
                    "depth %u, entries %u\n",
            (unsigned)g_injected, (unsigned)free_before,
            (unsigned)fs.free_blocks, (unsigned long long)din.size,
            (unsigned)din.blocks, (unsigned)ext4_rd16(din.i_block + 6),
            (unsigned)ext4_rd16(din.i_block + 2));
    CHECK(fs.free_blocks == free_before);
    CHECK(din.size == 4u * bs);
    CHECK(din.blocks == 4u * (bs / 512u));
    CHECK(ext4_rd16(din.i_block + 6) == 0u);
    CHECK(ext4_rd16(din.i_block + 2) == 4u);
    CHECK(remount(&fs) == 0);
    CHECK(fs.free_blocks == free_before);
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    CHECK(din.size == 4u * bs);
    CHECK(ext4_lookup(&fs, dir, name) == 0u);
    /* retry: data block + the promoted leaf are both charged */
    CHECK(ext4_creat(&fs, dir, name) != 0u);
    CHECK(fs.free_blocks + 2u == free_before);
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    CHECK(din.size == 5u * bs);
    CHECK(din.blocks == 6u * (bs / 512u));
    CHECK(ext4_rd16(din.i_block + 6) == 1u);
    CHECK(ext4_rd16(din.i_block + 2) == 1u);
    CHECK(ext4_lookup(&fs, dir, name) != 0u);
  }

  /* ---- case C: depth-1 leaf rewritten in place, growth to 6 blocks ---- */
  {
    UINT32 need = cap0 + 4u * cap_other;
    int    rc;

    if (fill_names(&fs, dir, idx + 1u, need) != 0) {
      CHECK(0 && "fill to block 5 failed");
    }
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    CHECK(din.size == 5u * bs);
    CHECK(ext4_rd16(din.i_block + 6) == 1u);
    leaf_blk = idx_block(din.i_block + 12u);
    CHECK(leaf_blk != 0u);
    CHECK(ext4_blk_read(&fs, leaf_blk, leaf_snap) == 0);
    CHECK(ext4_rd16(leaf_snap) == EXT4_EXTENT_MAGIC);
    CHECK(ext4_rd16(leaf_snap + 6) == 0u);
    CHECK(ext4_rd16(leaf_snap + 2) == 5u);
    free_before = fs.free_blocks;
    idx = need + 1u;                  /* growth to 6 blocks: in-leaf insert */
    make_name(name, idx);
    arm_dir_inode(&fs, dir, 6u * bs, bs);
    rc = ext4_creat(&fs, dir, name) == 0u ? -1 : 0;
    CHECK(g_injected == 1u);
    CHECK(rc == -1);
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    fprintf(stderr, "case C: injected %u, free %u->%u, size %llu, blocks %u, "
                    "leaf %llu\n",
            (unsigned)g_injected, (unsigned)free_before,
            (unsigned)fs.free_blocks, (unsigned long long)din.size,
            (unsigned)din.blocks, (unsigned long long)leaf_blk);
    CHECK(fs.free_blocks == free_before);
    CHECK(din.size == 5u * bs);
    CHECK(din.blocks == 6u * (bs / 512u));
    CHECK(ext4_rd16(din.i_block + 6) == 1u);
    CHECK(ext4_blk_read(&fs, leaf_blk, cur) == 0);
    CHECK(memcmp(cur, leaf_snap, bs) == 0);
    CHECK(remount(&fs) == 0);
    CHECK(fs.free_blocks == free_before);
    CHECK(ext4_blk_read(&fs, leaf_blk, cur) == 0);
    CHECK(memcmp(cur, leaf_snap, bs) == 0);
    CHECK(ext4_lookup(&fs, dir, name) == 0u);
    CHECK(ext4_creat(&fs, dir, name) != 0u);
    CHECK(fs.free_blocks + 1u == free_before); /* data block only */
    CHECK(inode_snapshot(&fs, dir, &din) == 0);
    CHECK(din.size == 6u * bs);
    CHECK(din.blocks == 7u * (bs / 512u));
    CHECK(ext4_lookup(&fs, dir, name) != 0u);
  }

  /* ======================= block-map volume =========================== */
  CHECK(remount(&fs) == 0);
  fs.feature_incompat &= ~EXT4_INCOMPAT_EXTENTS;
  {
    UINT32 bdir = ext4_mkdir(&fs, ROOT_INO, "b");
    UINT32 bsize;

    CHECK(bdir != 0u);
    CHECK(inode_snapshot(&fs, bdir, &din) == 0);
    CHECK((din.flags & EXT4_INODE_FLAG_EXTENTS) == 0u);
    CHECK(ext4_rd32(din.i_block) != 0u);
    CHECK(din.size == bs);

    /* ---- case D: direct slot, growth to 2 blocks --------------------- */
    CHECK(fill_names(&fs, bdir, 1u, cap0) == 0);
    CHECK(inode_snapshot(&fs, bdir, &din) == 0);
    CHECK(din.size == bs);
    free_before = fs.free_blocks;
    idx = cap0 + 1u;
    make_name(name, idx);
    arm_dir_inode(&fs, bdir, 2u * bs, bs);
    CHECK(ext4_creat(&fs, bdir, name) == 0u);
    CHECK(g_injected == 1u);
    CHECK(inode_snapshot(&fs, bdir, &din) == 0);
    fprintf(stderr, "case D: injected %u, free %u->%u, size %llu, blocks %u\n",
            (unsigned)g_injected, (unsigned)free_before,
            (unsigned)fs.free_blocks, (unsigned long long)din.size,
            (unsigned)din.blocks);
    CHECK(fs.free_blocks == free_before);
    CHECK(din.size == bs);
    CHECK(din.blocks == bs / 512u);
    CHECK(remount(&fs) == 0);
    CHECK(fs.free_blocks == free_before);
    CHECK(inode_snapshot(&fs, bdir, &din) == 0);
    CHECK(din.size == bs);
    CHECK(ext4_lookup(&fs, bdir, name) == 0u);
    CHECK(ext4_creat(&fs, bdir, name) != 0u);
    CHECK(fs.free_blocks + 1u == free_before);
    CHECK(inode_snapshot(&fs, bdir, &din) == 0);
    CHECK(din.size == 2u * bs);
    CHECK(din.blocks == 2u * (bs / 512u));

    /* ---- case E: fresh single indirect block, growth to 13 blocks ---- */
    {
      UINT32 need = cap0 + 11u * cap_other; /* names before growth to 13 */

      if (fill_names(&fs, bdir, idx + 1u, need) != 0) {
        CHECK(0 && "fill blockmap dir to 12 blocks failed");
      }
      CHECK(inode_snapshot(&fs, bdir, &din) == 0);
      CHECK(din.size == 12u * bs);
      CHECK(din.blocks == 12u * (bs / 512u));
      CHECK(ext4_rd32(din.i_block + 12u * 4u) == 0u); /* no indirect yet */
      free_before = fs.free_blocks;
      idx = need + 1u;                /* growth to 13 blocks: indirect */
      make_name(name, idx);
      arm_dir_inode(&fs, bdir, 13u * bs, bs);
      CHECK(ext4_creat(&fs, bdir, name) == 0u);
      CHECK(g_injected == 1u);
      CHECK(inode_snapshot(&fs, bdir, &din) == 0);
      fprintf(stderr, "case E: injected %u, free %u->%u, size %llu, blocks %u\n",
              (unsigned)g_injected, (unsigned)free_before,
              (unsigned)fs.free_blocks, (unsigned long long)din.size,
              (unsigned)din.blocks);
      CHECK(fs.free_blocks == free_before);
      CHECK(din.size == 12u * bs);
      CHECK(din.blocks == 12u * (bs / 512u));
      CHECK(ext4_rd32(din.i_block + 12u * 4u) == 0u);
      CHECK(remount(&fs) == 0);
      CHECK(fs.free_blocks == free_before);
      CHECK(inode_snapshot(&fs, bdir, &din) == 0);
      CHECK(din.size == 12u * bs);
      CHECK(ext4_lookup(&fs, bdir, name) == 0u);
      CHECK(ext4_creat(&fs, bdir, name) != 0u);
      CHECK(fs.free_blocks + 2u == free_before); /* data + indirect */
      CHECK(inode_snapshot(&fs, bdir, &din) == 0);
      CHECK(din.size == 13u * bs);
      CHECK(din.blocks == 14u * (bs / 512u));
      CHECK(ext4_rd32(din.i_block + 12u * 4u) != 0u);
      CHECK(ext4_lookup(&fs, bdir, name) != 0u);
    }
    bsize = bs; /* keep -Wunused silence on older compilers */
    (void)bsize;
  }

  CHECK(ext4_sync(&fs) == 0);
  fprintf(stderr, "[EXT4-DIRGROW-FAIL] %u checks, %u failures (detect=%d)\n",
          checks, failures, detect);
  free(leaf_snap);
  free(cur);
  return failures == 0u ? 0 : 1;
}
