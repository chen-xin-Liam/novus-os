/**
 * Novus OS - ext4 directory growth self test (host).
 *
 * Runs the real fs/ext4/dir.c against a RAM disk whose allocator and inode
 * table are stubbed, so the "directory block is full, append another one"
 * path can be checked without a kernel. What it pins down is the inode
 * accounting that goes with the growth: i_size and i_blocks both grow by one
 * block. Growing only i_size left every multi-block directory claiming one
 * block less than it owned, which e2fsck reports as "i_blocks is N, should
 * be M".
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

#define BLOCKS 256u
#define DIR_INO 5u
#define NEW_INO 12u
#define DIR_BLK 50u
#define NEW_BLK 77u
#define DIR_GEN 0x1234u

static UINT8 medium[BLOCKS][EXT4_BLOCK_MAX];
static ext4_fs_t fs;
static UINT32 checks, failures;

/* What the stubs saw. */
static UINT32 add_calls;
static UINT32 add_lblk, add_len;
static UINT64 add_phys;
static UINT32 ino_writes;
static UINT32 dir_writes;
static ext4_inode_t last_dir_inode; /* last write of DIR_INO */
static UINT32 last_dir_ino;
static UINT32 inode_allocs;
static UINT32 block_allocs;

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
  block_allocs++;
  *out = NEW_BLK;
  return 0;
}

int ext4_free_block(ext4_fs_t *f, UINT64 blk) {
  (void)f;
  (void)blk;
  return 0;
}

int ext4_alloc_inode(ext4_fs_t *f, UINT32 *out) {
  (void)f;
  inode_allocs++;
  *out = NEW_INO;
  return 0;
}

int ext4_free_inode(ext4_fs_t *f, UINT32 ino) {
  (void)f;
  (void)ino;
  return 0;
}

int ext4_group_update(ext4_fs_t *f, UINT32 g) {
  (void)f;
  (void)g;
  return 0;
}

/* One extent: logical block 0..n of the directory lives at DIR_BLK. The
 * append path only ever asks for block 0. */
int ext4_map_block(ext4_fs_t *f, UINT32 ino, const ext4_inode_t *in,
                   UINT32 lblk, UINT64 *phys) {
  UINT32 n = (UINT32)(in->size / f->block_size);

  (void)ino;

  if (in->size == 0u) {
    n = 1u;
  }
  if (lblk >= n) {
    return 0;
  }
  *phys = DIR_BLK + lblk;
  return 1;
}

int ext4_add_extent(ext4_fs_t *f, UINT32 ino, ext4_inode_t *in, UINT32 lblk,
                    UINT32 len, UINT64 phys) {
  (void)f;
  (void)ino;
  (void)in;
  add_calls++;
  add_lblk = lblk;
  add_len = len;
  add_phys = phys;
  /* The real one only charges metadata leaves to i_blocks; the data block it
   * is told about belongs to the caller's accounting. */
  return 0;
}

/* This fixture is an extents volume: its inodes carry an extent tree, so the
 * directory growth path never takes the classic block-map branch. Both symbols
 * exist because dir.c links against them. */
int ext4_extents_on(ext4_fs_t *f) {
  (void)f;
  return 1;
}

int blockmap_link(ext4_fs_t *f, ext4_inode_t *in, UINT32 lblk, UINT64 blk) {
  (void)f;
  (void)in;
  (void)lblk;
  (void)blk;
  return -1;
}

/* The rollback pair dir.c links against for its block-map branch; this
 * fixture never takes that branch (its inode carries an extent tree). */
int ext4_blockmap_link_snap(ext4_fs_t *f, const ext4_inode_t *in, UINT32 lblk) {
  (void)f;
  (void)in;
  (void)lblk;
  return 0;
}

int ext4_blockmap_link_undo(ext4_fs_t *f, const ext4_inode_t *now, UINT32 lblk,
                            UINT64 newblk) {
  (void)f;
  (void)now;
  (void)lblk;
  (void)newblk;
  return 0;
}

int ext4_inode_read(ext4_fs_t *f, UINT32 ino, ext4_inode_t *out) {
  (void)f;
  if (ino != DIR_INO) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  out->mode = 0x41EDu; /* S_IFDIR | 0755 */
  out->links = 2;
  out->flags = EXT4_INODE_FLAG_EXTENTS;
  out->size = fs.block_size; /* one block so far */
  out->blocks = fs.block_size / 512u; /* and it is counted */
  out->gen = DIR_GEN;
  /* A leaf extent tree with one run: logical 0 -> DIR_BLK. */
  ext4_wr16(out->i_block + 0, EXT4_EXTENT_MAGIC);
  ext4_wr16(out->i_block + 2, 1);
  ext4_wr16(out->i_block + 4, EXT4_EXTENTS_PER_LEAF);
  ext4_wr16(out->i_block + 6, 0);
  ext4_wr32(out->i_block + 12, 0);
  ext4_wr16(out->i_block + 16, 1);
  ext4_wr16(out->i_block + 18, (UINT16)((UINT64)DIR_BLK >> 32));
  ext4_wr32(out->i_block + 20, (UINT32)(DIR_BLK & 0xFFFFFFFFu));
  return 0;
}

int ext4_inode_write(ext4_fs_t *f, UINT32 ino, const ext4_inode_t *in) {
  (void)f;
  ino_writes++;
  if (ino == DIR_INO) {
    dir_writes++;
    last_dir_ino = ino;
    last_dir_inode = *in;
  }
  return 0;
}

int ext4_inode_truncate(ext4_fs_t *f, UINT32 ino) {
  (void)f;
  (void)ino;
  return 0;
}

/* dir.c asks before it removes the last name; this harness never deletes a
 * file with data, so "yes, freeable" is the honest answer. */
int ext4_inode_can_free(ext4_fs_t *f, UINT32 ino) {
  (void)f;
  (void)ino;
  return 1;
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

static UINT32 rd16(const UINT8 *p) {
  return (UINT16)(p[0] | ((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT32 rec_len(UINT32 name_len) {
  return (8u + name_len + 3u) & ~(UINT32)3u;
}

/* Append one entry that covers `rec` bytes of the block. */
static UINT32 put_entry(UINT8 *blk, UINT32 off, UINT32 rec, UINT32 ino,
                        const char *name, UINT8 type) {
  UINT32 nlen = (UINT32)strlen(name);

  wr32(blk + off + 0, ino);
  wr16(blk + off + 4, (UINT16)rec);
  blk[off + 6] = (UINT8)nlen;
  blk[off + 7] = type;
  memcpy(blk + off + 8u, name, nlen);
  if (rec > nlen + 8u) {
    memset(blk + off + 8u + nlen, 0, rec - nlen - 8u);
  }
  return off + rec;
}

/* Fill block 0 of the directory with records that leave no slack at all: the
 * only way to add a name then is a second block. */
static void build_full_dir_block(UINT8 *blk, UINT32 bs) {
  char name[256];
  UINT32 off;

  memset(blk, 0, bs);
  off = put_entry(blk, 0, 12u, DIR_INO, ".", EXT4_FT_DIR);
  off = put_entry(blk, off, 12u, 2u, "..", EXT4_FT_DIR);
  /* 15 names of 245 characters: every record is exactly its rounded length,
   * so there is not one byte of slack. */
  memset(name, 'a', sizeof(name));
  name[245] = '\0';
  for (UINT32 i = 0; i < 15u; i++) {
    name[0] = (char)('a' + (i % 26u));
    off = put_entry(blk, off, rec_len(245u), 100u + i, name, EXT4_FT_REG_FILE);
  }
  /* The last record takes whatever is left (232 bytes: a 224-byte name). */
  name[224] = '\0';
  off = put_entry(blk, off, bs - off, 200u, name, EXT4_FT_REG_FILE);
  if (off != bs) {
    fprintf(stderr, "dir fixture is %u bytes, block is %u\n", off, bs);
  }
}

/* Same shape, but the tail is a deleted record instead of a live one: the
 * scanner treats a deleted record as owning its whole length, so this block
 * has room and must not cost another block. */
static void build_dir_block_with_hole(UINT8 *blk, UINT32 bs) {
  char name[256];
  UINT32 off;

  memset(blk, 0, bs);
  off = put_entry(blk, 0, 12u, DIR_INO, ".", EXT4_FT_DIR);
  off = put_entry(blk, off, 12u, 2u, "..", EXT4_FT_DIR);
  memset(name, 'a', sizeof(name));
  name[245] = '\0';
  for (UINT32 i = 0; i < 14u; i++) {
    name[0] = (char)('a' + (i % 26u));
    off = put_entry(blk, off, rec_len(245u), 100u + i, name, EXT4_FT_REG_FILE);
  }
  /* A deleted record (inode 0) covering the rest of the block. */
  put_entry(blk, off, bs - off, 0u, "", EXT4_FT_UNKNOWN);
}

int main(void) {
  UINT32 ino;
  UINT32 bs;

  memset(&fs, 0, sizeof(fs));
  memset(medium, 0, sizeof(medium));
  fs.block_size = EXT4_BLOCK_MAX;
  fs.block_shift = 2;
  fs.inodes_per_group = 16;
  fs.inode_size = 256;
  fs.blocks_count = BLOCKS;
  fs.group_count = 1;
  fs.metadata_csum = 0;
  bs = fs.block_size;

  build_full_dir_block(medium[DIR_BLK], bs);

  /* No slack in any existing block: the entry can only go into a fresh one. */
  ino = ext4_creat(&fs, DIR_INO, "new.txt");
  CHECK(ino == NEW_INO);
  CHECK(inode_allocs == 1);
  CHECK(block_allocs == 1);
  CHECK(add_calls == 1);
  CHECK(add_lblk == 1); /* the block after the one it had */
  CHECK(add_len == 1);
  CHECK(add_phys == NEW_BLK);

  /* The directory inode now describes two blocks - in i_size and in
   * i_blocks. The second one is the field that used to be left behind. */
  CHECK(dir_writes == 1);
  CHECK(last_dir_ino == DIR_INO);
  CHECK(last_dir_inode.size == (UINT64)bs * 2u);
  CHECK(last_dir_inode.blocks == 2u * (bs / 512u));
  CHECK(last_dir_inode.links == 2u); /* adding a file is not a new link */
  CHECK(last_dir_inode.gen == DIR_GEN);

  /* The new block starts with the entry just created, and its tail record
   * covers the rest of the block. */
  CHECK(rd32(medium[NEW_BLK] + 0) == NEW_INO);
  CHECK(rd16(medium[NEW_BLK] + 4) == rec_len(7u));
  CHECK(medium[NEW_BLK][6] == 7u);
  CHECK(medium[NEW_BLK][7] == EXT4_FT_REG_FILE);
  CHECK(memcmp(medium[NEW_BLK] + 8u, "new.txt", 7u) == 0);
  {
    UINT32 off = rec_len(7u);

    CHECK(rd32(medium[NEW_BLK] + off) == 0u);
    CHECK(rd16(medium[NEW_BLK] + off + 4) == bs - off);
  }

  /* A directory with room in its block must not allocate another one - and
   * must not touch the inode either, since neither i_size nor i_blocks
   * changes. */
  build_dir_block_with_hole(medium[DIR_BLK], bs);
  block_allocs = 0;
  add_calls = 0;
  dir_writes = 0;
  ino = ext4_creat(&fs, DIR_INO, "more.txt");
  CHECK(ino == NEW_INO);
  CHECK(add_calls == 0);
  CHECK(block_allocs == 0);
  CHECK(dir_writes == 0);
  CHECK(rd32(medium[DIR_BLK] + 0) == DIR_INO); /* "." untouched */
  {
    /* The deleted record owned its whole length, so the new name takes all
     * of it: one record from 3608 to the end of the block. */
    UINT32 off = 24u + 14u * 256u;

    CHECK(rd32(medium[DIR_BLK] + off) == NEW_INO);
    CHECK(rd16(medium[DIR_BLK] + off + 4) == bs - off);
    CHECK(medium[DIR_BLK][off + 6] == 8u);
    CHECK(memcmp(medium[DIR_BLK] + off + 8u, "more.txt", 8u) == 0);
  }

  printf("ext4 dir grow selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
