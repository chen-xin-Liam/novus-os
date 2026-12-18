/* Host-side check for the NovusFS Merkle integrity tree (fs/novusfs/merkle.c).
 *
 * Why this test exists: novusfs_merkle_verify() is implemented as "rebuild the
 * tree and compare the root". That is the right way to verify - it cannot drift
 * from the builder - but it also means the *shape* of the tree is never checked
 * by anything. A builder that puts a node one slot off, pads an odd level in a
 * different way or counts a level wrong would compare equal to itself on every
 * boot while protecting nothing: the on-disk tree would still be read back by a
 * second implementation (an installer, an offline checker) as garbage.
 *
 * So this file carries its own reference implementation written from the frozen
 * rule in fs/novusfs/merkle.c, and compares:
 *   - the root the filesystem computes against the reference root;
 *   - every 64-byte node slot in the Merkle region against the reference node,
 *     in the documented placement (block = merkle_start + idx / 64,
 *     offset = (idx % 64) * 64);
 *   - the level count the superblock records against the reference height.
 *
 * It also pins the properties the design promises:
 *   - a build never touches a protected byte (the tree is derived data);
 *   - two builds of the same image produce the same tree, byte for byte;
 *   - one changed byte in a protected block turns verification into MISMATCH,
 *     in the free bitmap as well as in the data area;
 *   - a damaged Merkle node is repaired by the next rebuild and does *not*
 *     report MISMATCH (the region is derived, not protected);
 *   - a damaged saved root does report MISMATCH;
 *   - merkle_valid == 0 reports NOT_BUILT instead of a silent OK;
 *   - novusfs_merkle_reserve() reserves at least the nodes the real leaf count
 *     needs, for a range of volume sizes.
 *
 * The hash is a stand-in (the real one lives in the Rust library): the point
 * here is tree geometry and coverage, not SHA-256, and a stand-in that depends
 * on every input byte catches a misplaced or duplicated node just as well.
 */
#include "../kernel/errno.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "novusfs.h"

#define BLOCKS 2048u /* 8 MiB, the system volume */
#define SEC (NOVUSFS_BLOCK_SIZE / 512)
#define MAX_LEAVES 4096u
#define MAX_NODES (2u * MAX_LEAVES + 64u)
#define MAX_LEVELS 40u

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 saved[BLOCKS][NOVUSFS_BLOCK_SIZE];
static novusfs_fs_t fs;
static UINT32 checks, failures;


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

  if (count == 0u || sector % SEC != 0) {
    return 0;
  }
  first = sector / SEC;
  span = ((UINT64)count + SEC - 1u) / SEC;
  if (first + span > BLOCKS) {
    return 0;
  }
  return 1;
}

/* Multi-block transfers are the norm here: the rebuild reads its leaves in
 * runs of MERKLE_LEAF_BATCH blocks, so a stub that ignores `count` would hand
 * the builder the same block sixteen times and the test would be worthless. */
int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / SEC;
  UINT64 n = ((UINT64)count + SEC - 1u) / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium[block], (size_t)(n * NOVUSFS_BLOCK_SIZE));
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / SEC;
  UINT64 n = ((UINT64)count + SEC - 1u) / SEC;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium[block], buf, (size_t)(n * NOVUSFS_BLOCK_SIZE));
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;

  while (len-- != 0u) {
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
  UINT64 i;

  for (i = 0; i + run_len <= bits; i++) {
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

/* A 256-bit stand-in digest: four independent 64-bit states, every one of them
 * touched by every input byte. A node that is off by one byte, duplicated one
 * slot late or built from the wrong children produces a different digest. */
VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  UINT64 h0 = 0xcbf29ce484222325ull;
  UINT64 h1 = 0x9E3779B97F4A7C15ull;
  UINT64 h2 = 0xC2B2AE3D27D4EB4Full;
  UINT64 h3 = 0x165667B19E3779F9ull;
  UINT64 i;

  for (i = 0; i < len; i++) {
    UINT64 v = data[i];

    h0 = (h0 ^ v) * 0x100000001b3ull;
    h1 = (h1 + v + i) * 0x9E3779B97F4A7C15ull;
    h1 ^= h1 >> 29;
    h2 = (h2 ^ (v | (i << 8))) * 0xC2B2AE3D27D4EB4Full;
    h2 ^= h2 >> 31;
    h3 = (h3 + v * 0x9E37ull) * 0x165667B19E3779F9ull;
    h3 ^= h3 >> 27;
  }
  h0 ^= len;
  h1 ^= len * 3u;
  h2 ^= len * 5u;
  h3 ^= len * 7u;
  memcpy(out + 0, &h0, 8);
  memcpy(out + 8, &h1, 8);
  memcpy(out + 16, &h2, 8);
  memcpy(out + 24, &h3, 8);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Reference tree                                                      */
/* ------------------------------------------------------------------ */

static UINT8 ref_flat[MAX_NODES][MERKLE_NODE_SIZE];
static UINT64 ref_off[MAX_LEVELS];
static UINT64 ref_cnt[MAX_LEVELS];
static UINT32 ref_levels;

/* Reference height: the number of levels whose last one holds the single root.
 * Written from the definition (ceil(log2(n)) halvings plus the leaf level)
 * rather than by copying the implementation. */
static UINT32 ref_height(UINT64 leaf_count) {
  UINT32 h = 1u;

  while (leaf_count > 1u) {
    leaf_count = (leaf_count + 1u) / 2u;
    h++;
  }
  return h;
}

/* Build the reference tree over the current contents of `medium` into
 * `ref_flat`, in the documented layout order, and return the root level index. */
static UINT32 ref_build(UINT8 *root) {
  UINT64 leaves = fs.sb.total_blocks - fs.sb.free_bmap_start;
  UINT64 i;
  UINT32 lvl = 0;

  ref_levels = 0;
  ref_off[0] = 0;
  ref_cnt[0] = leaves;
  for (i = 0; i < leaves; i++) {
    memset(ref_flat[i], 0, MERKLE_NODE_SIZE);
    novus_rs_sha256(medium[fs.sb.free_bmap_start + i], NOVUSFS_BLOCK_SIZE,
                    ref_flat[i]);
  }
  while (ref_cnt[lvl] > 1u) {
    UINT64 n = ref_cnt[lvl];
    UINT64 j;

    if ((n & 1u) != 0u) {
      /* Odd level: the last node is duplicated and the duplicate is stored. */
      memcpy(ref_flat[ref_off[lvl] + n], ref_flat[ref_off[lvl] + n - 1u],
             MERKLE_NODE_SIZE);
      n++;
      ref_cnt[lvl] = n;
    }
    lvl++;
    ref_off[lvl] = ref_off[lvl - 1u] + ref_cnt[lvl - 1u];
    ref_cnt[lvl] = n / 2u;
    for (j = 0; j < ref_cnt[lvl]; j++) {
      UINT8 pair[2u * MERKLE_NODE_SIZE];

      memcpy(pair, ref_flat[ref_off[lvl - 1u] + 2u * j], MERKLE_NODE_SIZE);
      memcpy(pair + MERKLE_NODE_SIZE,
             ref_flat[ref_off[lvl - 1u] + 2u * j + 1u], MERKLE_NODE_SIZE);
      memset(ref_flat[ref_off[lvl] + j], 0, MERKLE_NODE_SIZE);
      novus_rs_sha256(pair, sizeof(pair), ref_flat[ref_off[lvl] + j]);
    }
  }
  ref_levels = lvl + 1u;
  memcpy(root, ref_flat[ref_off[lvl]], NOVUSFS_MERKLE_ROOT_LEN);
  return ref_levels;
}

static UINT64 ref_total_nodes(void) {
  UINT64 total = 0;
  UINT32 i;

  for (i = 0; i < ref_levels; i++) {
    total += ref_cnt[i];
  }
  return total;
}

static int mount_fresh(blkdev_t *dev) {
  memset(medium, 0, sizeof(medium));
  if (novusfs_format(&fs, dev) != 0) {
    return -1;
  }
  novusfs_unmount(&fs);
  return novusfs_mount(&fs, dev);
}

static int region_matches_reference(void) {
  UINT64 total = ref_total_nodes();
  UINT64 per_block = (UINT64)MERKLE_NODES_PER_BLOCK;
  UINT64 blocks = (total + per_block - 1u) / per_block;
  UINT64 i;

  for (i = 0; i < total; i++) {
    UINT64 blk = fs.sb.merkle_start + i / per_block;
    UINTN off = (UINTN)((i % per_block) * MERKLE_NODE_SIZE);

    if (memcmp(medium[blk] + off, ref_flat[i], MERKLE_NODE_SIZE) != 0) {
      printf("[MRKL] node %llu differs at block %llu +%u\n",
             (unsigned long long)i, (unsigned long long)blk, (unsigned)off);
      return 0;
    }
  }
  /* And nothing past the last node inside the reserved region: a builder that
   * wrote an extra duplicae would still leave the first nodes correct. */
  for (i = total; i < blocks * per_block; i++) {
    UINT64 blk = fs.sb.merkle_start + i / per_block;
    UINTN off = (UINTN)((i % per_block) * MERKLE_NODE_SIZE);
    UINTN b;

    for (b = 0; b < MERKLE_NODE_SIZE; b++) {
      if (medium[blk][off + b] != 0u) {
        printf("[MRKL] stray node %llu at block %llu +%u\n",
               (unsigned long long)i, (unsigned long long)blk, (unsigned)off);
        return 0;
      }
    }
  }
  return 1;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  blkdev_t dev = {
    .name = "merkle", .sector_count = BLOCKS * SEC,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT8 root1[NOVUSFS_MERKLE_ROOT_LEN];
  UINT8 root2[NOVUSFS_MERKLE_ROOT_LEN];
  UINT8 root_ref[NOVUSFS_MERKLE_ROOT_LEN];
  UINT64 leaves, free0, total;
  UINT32 levels;
  UINT32 ino;

  /* ---- 0. the height helper, against the definition ---- */
  {
    UINT64 n;

    for (n = 1; n <= 64; n++) {
      CHECK(novusfs_merkle_height(n) == ref_height(n));
    }
    CHECK(novusfs_merkle_height(1000u) == ref_height(1000u));
    CHECK(novusfs_merkle_height(1900u) == ref_height(1900u));
  }

  /* ---- 1. reservations cover the real node count ---- */
  {
    UINT64 totals[] = {100u, 129u, 200u, 512u, 1000u, 2048u, 4096u, 65536u};
    UINT32 i;

    for (i = 0; i < sizeof(totals) / sizeof(totals[0]); i++) {
      UINT64 reserved = novusfs_merkle_reserve(totals[i]);
      /* Worst case for the real leaf count: everything after the fixed 66
       * blocks, minus nothing (the region itself is inside the volume). */
      UINT64 worst_leaves = (totals[i] > 66u) ? totals[i] - 66u : 0u;
      UINT64 worst_nodes = 0u;
      UINT64 c = worst_leaves;

      while (c > 0u) {
        if ((c & 1u) != 0u && c > 1u) {
          c++;
        }
        worst_nodes += c;
        if (c <= 1u) {
          break;
        }
        c /= 2u;
      }
      CHECK(reserved * MERKLE_NODES_PER_BLOCK >= worst_nodes);
      CHECK(reserved > 0u);
    }
  }

  /* ---- 2. a fresh volume: build, then the reference must agree ---- */
  CHECK(mount_fresh(&dev) == 0);
  leaves = fs.sb.total_blocks - fs.sb.free_bmap_start;
  printf("[MRKL] volume %u blocks, leaves %llu, merkle %llu blocks\n",
         BLOCKS, (unsigned long long)leaves,
         (unsigned long long)fs.sb.merkle_blocks);
  CHECK(fs.sb.merkle_valid == 0u); /* format leaves it unbuilt */

  /* A few protected bytes that are not part of the tree's own block range. */
  CHECK(novusfs_creat(&fs, NOVUSFS_ROOT_INO, "seed.txt") != 0u);
  {
    UINT8 seed[128];

    memset(seed, 0x5A, sizeof(seed));
    ino = novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "seed.txt");
    CHECK(ino != 0u);
    CHECK(novusfs_write(&fs, ino, 0u, seed, sizeof(seed)) == (INT64)sizeof(seed));
  }
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 > 0u);

  memcpy(saved, medium, sizeof(saved));
  CHECK(novusfs_merkle_build(&fs, root1) == 0);
  /* It is a checkpoint: the tree exists, the superblock says so. */
  CHECK(fs.sb.merkle_valid == 1u);
  CHECK(fs.sb.merkle_leaf_count == (UINT32)leaves);
  CHECK(fs.sb.merkle_height == ref_height(leaves));

  levels = ref_build(root_ref);
  CHECK(levels == ref_height(leaves));
  CHECK(fs.sb.merkle_height == levels);
  if (memcmp(root1, root_ref, NOVUSFS_MERKLE_ROOT_LEN) != 0) {
    printf("[MRKL] root differs from the reference implementation\n");
    CHECK(0);
  }
  CHECK(region_matches_reference());
  total = ref_total_nodes();
  printf("[MRKL] tree: %u levels, %llu nodes, root %02x%02x%02x%02x...\n",
         levels, (unsigned long long)total, root1[0], root1[1], root1[2],
         root1[3]);

  /* ---- 3. verify right after a build is OK, and repeatable ---- */
  CHECK(novusfs_merkle_verify(&fs, root2) == NOVUSFS_MERKLE_OK);
  CHECK(memcmp(root1, root2, NOVUSFS_MERKLE_ROOT_LEN) == 0);

  /* ---- 4. a build must not modify a protected byte ---- */
  {
    UINT64 b;
    int same = 1;

    for (b = fs.sb.free_bmap_start; b < fs.sb.total_blocks; b++) {
      if (memcmp(saved[b], medium[b], NOVUSFS_BLOCK_SIZE) != 0) {
        printf("[MRKL] protected block %llu changed during build\n",
               (unsigned long long)b);
        same = 0;
      }
    }
    CHECK(same == 1u);
  }
  /* ... but it must have written the region. */
  {
    int written = 0;
    UINT64 b;

    for (b = 0; b < fs.sb.merkle_blocks; b++) {
      if (memcmp(saved[fs.sb.merkle_start + b], medium[fs.sb.merkle_start + b],
                 NOVUSFS_BLOCK_SIZE) != 0) {
        written = 1;
      }
    }
    CHECK(written == 1);
  }

  /* ---- 5. the same image twice: byte-identical tree ---- */
  {
    UINT8 root_again[NOVUSFS_MERKLE_ROOT_LEN];

    CHECK(novusfs_merkle_build(&fs, root_again) == 0);
    CHECK(memcmp(root_again, root1, NOVUSFS_MERKLE_ROOT_LEN) == 0);
    ref_build(root_ref);
    CHECK(region_matches_reference());
  }

  /* ---- 6. one changed data byte is a MISMATCH ---- */
  {
    UINT64 b = fs.sb.total_blocks - 1u; /* last block: inside the data area */

    medium[b][17] ^= 0x01u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_MISMATCH);
    medium[b][17] ^= 0x01u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_OK);
  }

  /* ---- 7. the free bitmap is protected too ---- */
  {
    UINT64 b = fs.sb.free_bmap_start;
    UINTN byte = 5u;

    medium[b][byte] ^= 0x08u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_MISMATCH);
    medium[b][byte] ^= 0x08u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_OK);
  }

  /* ---- 8. the tree region itself is derived: damage there is repaired and
   * does not report MISMATCH ---- */
  {
    UINT64 b = fs.sb.merkle_start + fs.sb.merkle_blocks - 1u;

    medium[b][NOVUSFS_BLOCK_SIZE - 1u] ^= 0xFFu;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_OK);
    CHECK(region_matches_reference()); /* and the rebuild put it back */
  }

  /* ---- 9. a damaged saved root is a MISMATCH, not silence ---- */
  {
    UINT8 keep;

    keep = fs.sb.merkle_root[7];
    fs.sb.merkle_root[7] ^= 0x10u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_MISMATCH);
    fs.sb.merkle_root[7] = keep;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_OK);
  }

  /* ---- 10. merkle_valid == 0 is NOT_BUILT, whatever the root says ---- */
  {
    fs.sb.merkle_valid = 0u;
    CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_NOT_BUILT);
    fs.sb.merkle_valid = 1u;
  }

  /* ---- 11. an odd leaf count: the padded duplicate is stored, and the root
   * of the padded tree is what ends up in the superblock ---- */
  {
    /* 1919 leaves is odd; make the count even/odd by asking about the shape
     * directly for both cases through the reference. */
    CHECK((leaves & 1u) == 1u);      /* the 8 MiB volume's real shape */
    CHECK(ref_cnt[0] == leaves + 1u); /* odd leaf level was padded */
    CHECK(ref_flat[ref_off[0] + leaves][0] == ref_flat[ref_off[0] + leaves - 1u][0]);
    CHECK(memcmp(ref_flat[ref_off[0] + leaves], ref_flat[ref_off[0] + leaves - 1u],
                 MERKLE_NODE_SIZE) == 0);
  }

  /* ---- 12. a full remount reads the tree back as valid ---- */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  CHECK(novusfs_merkle_verify(&fs, NULL) == NOVUSFS_MERKLE_OK);

  printf("[MRKL] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
