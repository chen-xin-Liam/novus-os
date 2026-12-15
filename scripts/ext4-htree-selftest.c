/**
 * Novus OS - ext4 indexed-directory write self test (host).
 *
 * Runs the real fs/ext4/dir.c against a RAM disk. The directory is shaped the
 * way Linux leaves it after it outgrows one block: block 0 is a dx_root
 * (".", "..", dx_root_info, two index entries), logical blocks 1 and 2 are
 * leaf record chains in hash order, and the inode carries EXT4_INDEX_FL.
 *
 * Before dir_deindex() every insert into such a directory failed. The test
 * checks that creat() converts it in place - flag cleared, no block
 * allocated, old leaf names still found - that the new name lands in block
 * 0's slack, that lookup and readdir see every name afterwards, and that
 * unlink works on a leaf entry. It also checks the refusal: a depth-1 tree
 * must keep failing and keep its flag rather than be half converted.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "ext4.h"
#include "ext4_int.h"

#define BLOCKS 512u
#define BS     EXT4_BLOCK_MAX
#define DIR_INO 1u
#define NEW_INO 2u
#define ALPHA_INO 3u
#define BETA_INO 4u

static UINT8 medium[BLOCKS][BS];
static ext4_fs_t fs;
static UINT32 checks, failures;
static UINT32 allocs, frees, inode_allocs;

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
  return -1; /* every block of the fixture is already spoken for */
}

int ext4_free_block(ext4_fs_t *f, UINT64 blk) {
  (void)f;
  (void)blk;
  frees++;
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

/* All fixture inodes live in the inode table block 10. */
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

static void put_dirent(UINT8 *blk, UINT32 off, UINT32 ino, UINT16 rec_len,
                       const char *name, UINT8 type) {
  UINT32 n = (UINT32)strlen(name);

  wr32(blk + off + 0, ino);
  wr16(blk + off + 4, rec_len);
  blk[off + 6] = (UINT8)n;
  blk[off + 7] = type;
  memcpy(blk + off + 8, name, n);
}

/* Inode table entry: flags, size, and an extent root mapping `nblocks`
 * logical blocks from physical `first`. */
static void put_inode(UINT32 ino, UINT32 flags, UINT64 size, UINT32 nblocks,
                      UINT64 first) {
  UINT32 index = (ino - 1u) % 16u;
  UINT8 *raw = medium[10] + index * 256u;
  UINT8 *eb = raw + 0x28;

  memset(raw, 0, 256u);
  wr16(raw + 0x00, 0100644);
  wr16(raw + 0x1A, 2);
  wr32(raw + 0x04, (UINT32)size);
  wr32(raw + 0x20, flags);
  wr16(eb + 0, EXT4_EXTENT_MAGIC);
  wr16(eb + 2, (UINT16)(nblocks != 0u ? 1u : 0u));
  wr16(eb + 4, 4);
  wr16(eb + 6, 0);
  if (nblocks != 0u) {
    wr32(eb + 12, 0);
    wr16(eb + 16, (UINT16)nblocks);
    wr16(eb + 18, (UINT16)(first >> 32));
    wr32(eb + 20, (UINT32)(first & 0xFFFFFFFFu));
  }
}

/* An htree directory on physical blocks 100..: block 0 is the dx_root, then
 * either two leaves (depth 0) or one dx_node plus two leaves (depth 1). The
 * index lists the leaves in hash order - block 2 before block 1 - which is
 * what a real index looks like, and is also what used to break the walk: the
 * node was read into the same buffer the child recursion then overwrote. */
static void build_indexed_dir(UINT8 depth) {
  UINT8 *root;
  UINT8 *leaf;
  UINT32 nblocks = (depth == 0u) ? 3u : 4u;

  memset(medium, 0, sizeof(medium));
  memset(&fs, 0, sizeof(fs));
  fs.block_size = BS;
  fs.block_shift = 2;
  fs.inodes_per_group = 16;
  fs.inode_size = 256;
  fs.blocks_count = BLOCKS;
  allocs = frees = inode_allocs = 0;

  root = medium[100];
  put_dirent(root, 0, DIR_INO, 12, ".", EXT4_FT_DIR);
  put_dirent(root, 12, DIR_INO, (UINT16)(BS - 12u), "..", EXT4_FT_DIR);
  /* dx_root_info at 24; entries at 32. Entry 0 is the count/limit word plus
   * the root block; the rest are {hash, logical block} pairs. */
  root[26] = 1;                     /* hash_version */
  root[27] = 8;                     /* info_length */
  root[30] = depth;                 /* indirect_levels */
  wr16(root + 32, (UINT16)((BS - 32u) / 8u)); /* countlimit */
  wr16(root + 34, 3);               /* count, entry 0 included */
  wr32(root + 36, 0);               /* entry 0 -> root block */
  wr32(root + 40, 0x22222222u);
  wr32(root + 44, 1);               /* first child: leaf, or the dx_node */
  wr32(root + 48, 0x33333333u);
  wr32(root + 52, 2);               /* second child (logical block 2) */

  if (depth != 0u) {
    UINT8 *node = medium[101];

    /* A dx_node: an 8-byte fake dirent covering the block, then the same
     * count/limit word and entries, with its own block in entry 0. */
    put_dirent(node, 0, 0, (UINT16)BS, "", EXT4_FT_UNKNOWN);
    wr16(node + 8, (UINT16)((BS - 8u) / 8u)); /* countlimit */
    wr16(node + 10, 3);                       /* count */
    wr32(node + 12, 1);             /* entry 0 -> this node */
    wr32(node + 16, 0x44444444u);
    wr32(node + 20, 3);             /* first leaf: logical block 3 (beta) */
    wr32(node + 24, 0x55555555u);
    wr32(node + 28, 2);             /* second leaf: logical block 2 (alpha) */
  }

  leaf = medium[depth == 0u ? 101u : 102u];
  put_dirent(leaf, 0, ALPHA_INO, 16, "alpha", EXT4_FT_REG_FILE);
  put_dirent(leaf, 16, 0, (UINT16)(BS - 16u), "", EXT4_FT_UNKNOWN);

  leaf = medium[depth == 0u ? 102u : 103u];
  put_dirent(leaf, 0, BETA_INO, 16, "beta", EXT4_FT_REG_FILE);
  put_dirent(leaf, 16, 0, (UINT16)(BS - 16u), "", EXT4_FT_UNKNOWN);

  put_inode(DIR_INO, EXT4_INODE_FLAG_EXTENTS | 0x1000u,
            (UINT64)nblocks * BS, nblocks, 100);
  put_inode(ALPHA_INO, EXT4_INODE_FLAG_EXTENTS, 0, 0, 0);
  put_inode(BETA_INO, EXT4_INODE_FLAG_EXTENTS, 0, 0, 0);
}

/* A one-block linear directory whose block is exactly full: "." / "..", then
 * 15 records of 264 bytes and a 112-byte tail. Every record's rec_len equals
 * the length its name needs, so no live record carries slack - the only place
 * a new name can go is the record the test deletes. */
static void build_full_linear_dir(void) {
  UINT8 *blk;
  UINT32 off = 24;
  UINT32 i;

  memset(medium, 0, sizeof(medium));
  memset(&fs, 0, sizeof(fs));
  fs.block_size = BS;
  fs.block_shift = 2;
  fs.inodes_per_group = 16;
  fs.inode_size = 256;
  fs.blocks_count = BLOCKS;
  allocs = frees = inode_allocs = 0;

  blk = medium[100];
  put_dirent(blk, 0, DIR_INO, 12, ".", EXT4_FT_DIR);
  put_dirent(blk, 12, DIR_INO, 12, "..", EXT4_FT_DIR);
  for (i = 0; i < 15u; i++) {
    /* 255-byte names: dir_rec_len(255) is 264, exactly the record size, so
     * there is no slack anywhere in this block. */
    char name[256];

    memset(name, 'x', sizeof(name));
    name[0] = 'f';
    name[1] = (char)('0' + (i / 10u) % 10u);
    name[2] = (char)('0' + i % 10u);
    name[254] = '\0';
    put_dirent(blk, off, 10u + i, 264, name, EXT4_FT_REG_FILE);
    off += 264;   /* 15 * 264 = 3960 -> off is 3984 */
  }
  /* The record the test deletes: a short name in an exactly sized record. */
  put_dirent(blk, off, 30, 16, "alpha", EXT4_FT_REG_FILE);
  off += 16;      /* 4000 */
  {
    char tail[89]; /* 88 bytes + NUL -> dir_rec_len 96 = the space left */

    memset(tail, 't', sizeof(tail));
    memcpy(tail, "last0", 5u);
    tail[88] = '\0';
    put_dirent(blk, off, 40, 96, tail, EXT4_FT_REG_FILE);
    blk[off + 6] = 88u;
  }
  put_inode(DIR_INO, EXT4_INODE_FLAG_EXTENTS, BS, 1, 100);
}

/* Offset of the first record with a zero inode inside `blk`. */
static UINT32 find_deleted_slot(UINT64 blk) {
  UINT32 off = 0;

  while (off + 8u <= BS) {
    UINT32 rec = rd16(medium[blk] + off + 4);

    if (rec < 8u) {
      break;
    }
    if (rd32(medium[blk] + off) == 0u) {
      return off;
    }
    off += rec;
  }
  return 0xFFFFFFFFu;
}

static UINT32 inode_field32(UINT32 ino, UINT32 off) {
  return rd32(medium[10] + ((ino - 1u) % 16u) * 256u + off);
}

static int name_in_block(UINT64 blk, const char *name) {
  UINT32 off = 0;
  UINT32 n = (UINT32)strlen(name);

  while (off + 8u <= BS) {
    UINT32 rec = rd16(medium[blk] + off + 4);
    UINT8  nlen = medium[blk][off + 6];

    if (rec < 8u) {
      return 0;
    }
    if (medium[blk][off] != 0u && nlen == n &&
        memcmp(medium[blk] + off + 8u, name, n) == 0) {
      return 1;
    }
    off += rec;
  }
  return 0;
}

static char rd_names[8][32];
static UINT32 rd_count;

static void readdir_cb(void *arg, UINT32 ino, const char *name) {
  (void)arg;
  (void)ino;
  if (rd_count < 8u) {
    strncpy(rd_names[rd_count], name, 31u);
    rd_names[rd_count][31] = '\0';
    rd_count++;
  }
}

int main(void) {
  UINT32 ino;
  int    rc;

  /* ---- reading an indexed directory with two leaves ------------------- */
  /* This is the shape that lost entries: the walk recursed into the first
   * leaf with the index node still in the bounce buffer, so the second entry
   * was decoded from leaf bytes. */
  build_indexed_dir(0);
  CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == ALPHA_INO);
  CHECK(ext4_lookup(&fs, DIR_INO, "beta") == BETA_INO);

  /* ---- creat() into an indexed directory ----------------------------- */
  ino = ext4_creat(&fs, DIR_INO, "gamma");
  CHECK(ino == NEW_INO);
  CHECK(inode_allocs == 1);
  /* Converted in place: no block allocation, index flag cleared, the
   * EXTENTS flag and the size untouched. */
  CHECK(allocs == 0);
  CHECK((inode_field32(DIR_INO, 0x20) & 0x1000u) == 0u);
  CHECK((inode_field32(DIR_INO, 0x20) & EXT4_INODE_FLAG_EXTENTS) != 0u);
  CHECK(inode_field32(DIR_INO, 0x04) == 3u * BS);
  /* The new record went into block 0's slack, right after "..". */
  CHECK(rd16(medium[100] + 16) == 12u);
  CHECK(rd32(medium[100] + 24) == NEW_INO);
  CHECK(medium[100][30] == 5u);
  CHECK(memcmp(medium[100] + 32, "gamma", 5) == 0);
  /* Leaves untouched, and every name is reachable through the linear path. */
  CHECK(name_in_block(101, "alpha") == 1);
  CHECK(name_in_block(102, "beta") == 1);
  CHECK(ext4_lookup(&fs, DIR_INO, "gamma") == NEW_INO);
  CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == ALPHA_INO);
  CHECK(ext4_lookup(&fs, DIR_INO, "beta") == BETA_INO);
  CHECK(ext4_lookup(&fs, DIR_INO, "nope") == 0u);

  rd_count = 0;
  CHECK(ext4_readdir(&fs, DIR_INO, readdir_cb, NULL) == 0);
  CHECK(rd_count == 5u);
  CHECK(strcmp(rd_names[0], ".") == 0);
  CHECK(strcmp(rd_names[1], "..") == 0);
  CHECK(strcmp(rd_names[2], "gamma") == 0);
  CHECK(strcmp(rd_names[3], "alpha") == 0);
  CHECK(strcmp(rd_names[4], "beta") == 0);

  /* ---- unlink() of a leaf entry in an indexed directory -------------- */
  build_indexed_dir(0);
  rc = ext4_unlink(&fs, DIR_INO, "alpha");
  CHECK(rc == 0);
  CHECK(rd32(medium[101]) == 0u);         /* record marked deleted in place */
  CHECK(name_in_block(102, "beta") == 1);
  CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == 0u);
  CHECK(ext4_lookup(&fs, DIR_INO, "beta") == BETA_INO);
  CHECK((inode_field32(DIR_INO, 0x20) & 0x1000u) == 0u);

  /* ---- a freed record is reused -------------------------------------- */
  /* A full linear block: 15 records of 264 bytes, "alpha" in a 16-byte record
   * and a 96-byte tail, so nothing fits anywhere except the space "alpha"
   * gives back. The delete folds that record into "f009" in front of it - the
   * block is left with no record whose inode is zero and one record that is 16
   * bytes longer - and the create has to land in exactly those bytes. */
  build_full_linear_dir();
  {
    const UINT32 hole = 24u + 15u * 264u; /* where "alpha" was: 3984 */

    rc = ext4_unlink(&fs, DIR_INO, "alpha");
    CHECK(rc == 0);
    CHECK(find_deleted_slot(100) == 0xFFFFFFFFu);
    CHECK(rd16(medium[100] + hole - 264u + 4) == 280u);

    ino = ext4_creat(&fs, DIR_INO, "zulu");
    CHECK(ino == NEW_INO);
    CHECK(allocs == 0);
    CHECK(rd32(medium[100] + hole) == NEW_INO);
    CHECK(rd16(medium[100] + hole + 4) == 16u);
    CHECK(medium[100][hole + 6] == 4u);
    CHECK(memcmp(medium[100] + hole + 8, "zulu", 4) == 0);
    /* The split gave "f009" its own record length back and left the tail
     * record at 4000 exactly as it was. */
    CHECK(rd16(medium[100] + hole - 264u + 4) == 264u);
    CHECK(rd32(medium[100] + hole + 16u) == 40u);
    CHECK(rd16(medium[100] + hole + 16u + 4) == 96u);
    CHECK(ext4_lookup(&fs, DIR_INO, "zulu") == NEW_INO);
    CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == 0u);
  }

  /* ---- depth 1 refuses instead of half converting -------------------- */
  /* A real two-level tree: the read path has to find both leaves through the
   * node, but a write may not linearise it - the node is not a record
   * chain, so clearing the flag would expose it as directory data. */
  build_indexed_dir(1);
  CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == ALPHA_INO);
  CHECK(ext4_lookup(&fs, DIR_INO, "beta") == BETA_INO);
  ino = ext4_creat(&fs, DIR_INO, "gamma");
  CHECK(ino == 0u);
  CHECK((inode_field32(DIR_INO, 0x20) & 0x1000u) != 0u); /* still indexed */
  CHECK(ext4_lookup(&fs, DIR_INO, "gamma") == 0u);
  CHECK(rd16(medium[100] + 16) == (UINT16)(BS - 12u)); /* ".." untouched */
  rc = ext4_unlink(&fs, DIR_INO, "alpha");
  CHECK(rc == -1);
  CHECK((inode_field32(DIR_INO, 0x20) & 0x1000u) != 0u);
  CHECK(ext4_lookup(&fs, DIR_INO, "alpha") == ALPHA_INO);

  printf("ext4 htree selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
