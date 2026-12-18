/**
 * Novus OS - NovusFS Merkle integrity tree, M3 (README 4.2.2).
 *
 * What is protected: every block from free_bmap_start to the end of the
 * image - the free-block bitmap, the inode table and the data area. The
 * WAL is excluded because it is replayed before verification runs, and
 * the Merkle region is excluded because a tree cannot cover the blocks
 * that store it. The superblock is protected by its own CRC-32 plus the
 * dual-copy rule (4.2.2), not by this tree.
 *
 * Tree shape (frozen):
 *   - one 64-byte SHA-256 node per protected block, in ascending block
 *     order, level 0;
 *   - parent = SHA-256(child_left || child_right), 128 bytes in;
 *   - a level with an odd node count is padded by duplicating its last
 *     node, and the duplicate is STORED, so the shape is a pure
 *     function of the leaf count and build and verify cannot drift;
 *   - levels = ceil(log2(leaf_count)) + 1, level 0 being the leaves and
 *     the last level holding the single root node.
 *
 * Node placement is the frozen rule of 4.2.2: node idx lives in block
 * merkle_start + idx / 64 at byte offset (idx % 64) * 64.
 *
 * Verification is implemented as a rebuild plus a comparison rather
 * than as a separate traversal. That is deliberate: a second traversal
 * would have to agree with the builder on the padding rule forever, and
 * any disagreement would show up only as a false alarm on a good disk.
 * The rebuild writes only the Merkle region, which is derived data, so
 * verifying never modifies anything that is protected.
 *
 * Nothing here panics. A tree that does not fit, a device that fails or
 * a root that mismatches is reported and left to the caller (README 17
 * and 18: the A core stops the boot, the filesystem itself does not).
 */

#include "novusfs.h"

/* A level count is halved on every step, so 32 levels covers 2^31
 * leaves - far more than any image this filesystem can address - while
 * keeping the level tables off the stack budget. */
#define MERKLE_MAX_LEVELS 32u

/* Leaf blocks read per device transfer while (re)building the tree. The
 * leaves are contiguous, so one call can carry a run of them; 16 blocks is
 * 64 KiB, which is large enough to amortise the per-transfer cost of a
 * firmware Block I/O call and small enough to stay a harmless allocation
 * next to the two block-sized buffers the rebuild already uses. */
#define MERKLE_LEAF_BATCH 16u

/* ------------------------------------------------------------------ */
/* Shape                                                               */
/* ------------------------------------------------------------------ */

UINT32 novusfs_merkle_height(UINT64 leaf_count) {
  UINT64 n = (leaf_count == 0) ? 1u : leaf_count;
  UINT32 levels = 1u;

  /* ceil(log2(n)) halvings to reach 1, plus the leaf level itself. */
  while (n > 1u) {
    n = (n + 1u) / 2u;
    levels++;
  }
  return levels;
}

/* Fill `counts` with the number of STORED nodes per level (already
 * padded to even where the level above needs a partner) and return the
 * number of levels. `counts` must hold MERKLE_MAX_LEVELS entries. */
static UINT32 merkle_levels(UINT64 leaf_count, UINT64 *counts) {
  UINT32 levels = 1u;
  UINT64 c = leaf_count;

  counts[0] = c;
  while (counts[levels - 1u] > 1u) {
    c = counts[levels - 1u];
    if ((c & 1u) != 0u) {
      c++; /* duplicate the last node so the level can be paired up */
    }
    counts[levels - 1u] = c;
    counts[levels] = c / 2u;
    levels++;
    if (levels >= MERKLE_MAX_LEVELS) {
      break; /* unreachable for any image this FS can address */
    }
  }
  return levels;
}

UINT64 novusfs_merkle_reserve(UINT64 total_blocks) {
  UINT64 fixed;
  UINT64 leaf;
  UINT64 nodes;

  /* Everything that precedes the Merkle region: both superblock copies
   * and the WAL. */
  fixed = (UINT64)NOVUSFS_SB_BACKUP + 1u + (UINT64)NOVUSFS_WAL_BLOCKS;
  if (total_blocks <= fixed) {
    return 0;
  }
  /* Size as if the region were absent. That over-estimates the leaf
   * count - the real one is smaller by merkle_blocks - and the estimate
   * only grows with the leaf count, so the reservation is sufficient.
   * The MERKLE_MAX_LEVELS slack covers the per-level odd padding. */
  leaf = total_blocks - fixed;
  nodes = 2u * leaf + (UINT64)MERKLE_MAX_LEVELS + 8u;
  return (nodes + MERKLE_NODES_PER_BLOCK - 1u) / MERKLE_NODES_PER_BLOCK;
}

/* ------------------------------------------------------------------ */
/* Node access, one cached block at a time                             */
/* ------------------------------------------------------------------ */
/* Reading a node always pulls a whole 4096-byte block, so sequential
 * access over a level costs one block read per 64 nodes instead of one
 * per node. */

typedef struct {
  novusfs_fs_t *fs;
  UINT8        *buf;
  UINT64        block;  /* block currently held in buf */
  UINTN         valid;  /* 1 == buf holds `block` */
  UINTN         dirty;  /* 1 == buf must be written back */
} merkle_cache_t;

static int cache_sync(merkle_cache_t *c) {
  if (c->valid && c->dirty) {
    if (novusfs_write_block(c->fs, c->block, c->buf) != 0) {
      return -1;
    }
    c->dirty = 0;
  }
  return 0;
}

static int cache_seek(merkle_cache_t *c, UINT64 node_idx) {
  UINT64 blk = c->fs->sb.merkle_start +
               node_idx / (UINT64)MERKLE_NODES_PER_BLOCK;

  if (c->valid && c->block == blk) {
    return 0;
  }
  if (cache_sync(c) != 0) {
    return -1;
  }
  if (novusfs_read_block(c->fs, blk, c->buf) != 0) {
    c->valid = 0;
    return -1;
  }
  c->block = blk;
  c->valid = 1;
  c->dirty = 0;
  return 0;
}

static UINTN node_off(UINT64 node_idx) {
  return (UINTN)((node_idx % (UINT64)MERKLE_NODES_PER_BLOCK) *
                 (UINT64)MERKLE_NODE_SIZE);
}

static int node_read(merkle_cache_t *c, UINT64 idx, UINT8 *out) {
  if (cache_seek(c, idx) != 0) {
    return -1;
  }
  memcpy(out, c->buf + node_off(idx), MERKLE_NODE_SIZE);
  return 0;
}

static int node_write(merkle_cache_t *c, UINT64 idx, const UINT8 *in) {
  if (cache_seek(c, idx) != 0) {
    return -1;
  }
  memcpy(c->buf + node_off(idx), in, MERKLE_NODE_SIZE);
  c->dirty = 1;
  return 0;
}

/* Read `count` consecutive blocks starting at `first` in one transfer.
 * `novusfs_read_block` deliberately moves exactly one block; the rebuild's
 * leaf walk is the one caller that wants a run, so the sector arithmetic
 * lives here instead of widening the block API. */
static int merkle_read_leaf_run(novusfs_fs_t *fs, UINT64 first, UINT64 count,
                                UINT8 *buf) {
  if (fs == NULL || fs->dev == NULL || buf == NULL || count == 0) {
    return -1;
  }
  if (fs->sb.total_blocks != 0 && first + count > fs->sb.total_blocks) {
    return -1; /* defensive: never issue an out-of-range transfer */
  }
  return blkdev_read(fs->dev, first * (UINT64)NOVUSFS_SECTORS_PER_BLOCK,
                     (UINTN)(count * (UINT64)NOVUSFS_SECTORS_PER_BLOCK), buf);
}

/* ------------------------------------------------------------------ */
/* Build / rebuild                                                     */
/* ------------------------------------------------------------------ */

/* Walk the protected region, write the tree into the Merkle region and
 * return the root in `root`. When `persist` is 0 the superblock is left
 * untouched, which is what verification needs. */
static int merkle_rebuild(novusfs_fs_t *fs, UINT8 *root, int persist) {
  UINT64 counts[MERKLE_MAX_LEVELS];
  UINT64 real_counts[MERKLE_MAX_LEVELS];
  UINT64 base[MERKLE_MAX_LEVELS];
  UINT64 leaf_count;
  UINT64 total_nodes = 0;
  UINT64 capacity;
  UINT32 levels;
  UINT32 lvl;
  /* One cache for both reading and writing, deliberately.
   *
   * Two caches would look tidier and would be wrong: the levels are laid
   * out consecutively, so the block a level writes into is often the
   * same block the next level reads from. A separate read cache would
   * then hold a copy from before the write - or, worse, read a block
   * from the device while the matching write is still sitting unflushed
   * in the write cache - and the root would come out different on every
   * rebuild. One cache makes the write visible to the read by
   * construction. */
  merkle_cache_t cache;
  UINT8 *databuf = NULL;
  UINT8  pair[2u * MERKLE_NODE_SIZE];
  UINT8  node[MERKLE_NODE_SIZE];
  int    rc = -1;

  if (fs == NULL || !fs->mounted || fs->sb.merkle_blocks == 0) {
    return -1;
  }
  if (fs->sb.total_blocks <= fs->sb.free_bmap_start) {
    return -1;
  }
  leaf_count = fs->sb.total_blocks - fs->sb.free_bmap_start;
  if (leaf_count == 0) {
    return -1;
  }

  levels = merkle_levels(leaf_count, counts);
  /* counts[] holds the *stored* width of each level: an odd level is
   * padded with one duplicated node so it can be paired. real_counts[]
   * holds how many of those slots carry a hash of their own; the last
   * slot of a padded level is a copy of the one before it. */
  real_counts[0] = leaf_count;
  for (lvl = 1; lvl < levels; lvl++) {
    real_counts[lvl] = (real_counts[lvl - 1u] + 1u) / 2u;
  }
  base[0] = 0;
  total_nodes = counts[0];
  for (lvl = 1; lvl < levels; lvl++) {
    base[lvl] = base[lvl - 1u] + counts[lvl - 1u];
    total_nodes += counts[lvl];
  }
  capacity = fs->sb.merkle_blocks * (UINT64)MERKLE_NODES_PER_BLOCK;
  if (total_nodes > capacity) {
    kputs("[MRKL] WARN region too small: need ");
    kputs_hex(total_nodes);
    kputs(" nodes, have ");
    kputs_hex(capacity);
    kputs("\n");
    return -1;
  }

  databuf = (UINT8 *)novusfs_alloc((UINT64)MERKLE_LEAF_BATCH * NOVUSFS_BLOCK_SIZE);
  cache.buf = (UINT8 *)novusfs_alloc(NOVUSFS_BLOCK_SIZE);
  if (databuf == NULL || cache.buf == NULL) {
    kputs("[MRKL] WARN out of memory for tree buffers\n");
    goto done;
  }
  cache.fs = fs; cache.block = 0; cache.valid = 0; cache.dirty = 0;

  /* Level 0: one hash per protected block.
   *
   * The leaves are the whole volume, so this is the loop that decides how
   * long a rebuild takes on real hardware. Reading one block per call means
   * one firmware transfer per 4 KiB - on a live USB medium that is thousands
   * of round trips for a few MiB of data. Consecutive leaf blocks are read
   * in runs of MERKLE_LEAF_BATCH blocks instead, which is the same bytes in
   * the same order with a fraction of the calls. */
  {
    UINT64 done_blocks = 0;

    while (done_blocks < leaf_count) {
      UINT64 run = leaf_count - done_blocks;
      UINT64 k;

      if (run > (UINT64)MERKLE_LEAF_BATCH) {
        run = (UINT64)MERKLE_LEAF_BATCH;
      }
      if (merkle_read_leaf_run(fs, fs->sb.free_bmap_start + done_blocks, run,
                               databuf) != 0) {
        kputs("[MRKL] WARN read failed at block ");
        kputs_hex(fs->sb.free_bmap_start + done_blocks);
        kputs("\n");
        goto done;
      }
      for (k = 0; k < run; k++) {
        /* A node slot is 64 bytes and holds a 32-byte digest, so the tail
         * has to be zeroed explicitly: sha256 fills only the first 32 bytes,
         * and leaving the rest to whatever the buffer last held would make
         * the root depend on stack contents instead of on the image - the
         * same build twice would produce two different roots. */
        memset(node, 0, MERKLE_NODE_SIZE);
        novus_rs_sha256(databuf + k * (UINT64)NOVUSFS_BLOCK_SIZE,
                        NOVUSFS_BLOCK_SIZE, node);
        if (node_write(&cache, base[0] + done_blocks + k, node) != 0) {
          goto done;
        }
      }
      done_blocks += run;
    }
  }
  /* Store the padding duplicate, if the leaf level was odd. */
  if (counts[0] > leaf_count) {
    if (node_read(&cache, base[0] + leaf_count - 1u, node) != 0) {
      goto done;
    }
    if (node_write(&cache, base[0] + leaf_count, node) != 0) {
      goto done;
    }
  }

  /* Higher levels: hash each pair of children.
   *
   * A level is only as wide as its children make it, and merkle_levels()
   * pads an odd level by one stored slot. That padding is not just a leaf
   * matter: for the 8 MiB volume the level above the leaves is 1920 -> 960
   * -> ... -> 30 -> 15, so the *second* level from the bottom is odd too
   * (15 nodes padded to 16). Hashing counts[lvl] pairs there asks for
   * children 30 and 31 of a 30-node level, which do not exist: the read
   * lands on the first two slots of the level being written, so the pad
   * node came out as a hash of its own level's head instead of the
   * duplicate of the last node the layout reserves space for. The root
   * then depends on nodes outside the level and no independent builder
   * can reproduce it, so the pad has to be stored for every level, right
   * after that level is complete and before its parent reads it. */
  for (lvl = 1; lvl < levels; lvl++) {
    UINT64 real = real_counts[lvl];
    UINT64 n = counts[lvl];
    UINT64 j;

    for (j = 0; j < real; j++) {
      UINT64 left = base[lvl - 1u] + 2u * j;

      if (node_read(&cache, left, pair) != 0) {
        goto done;
      }
      if (node_read(&cache, left + 1u, pair + MERKLE_NODE_SIZE) != 0) {
        goto done;
      }
      memset(node, 0, MERKLE_NODE_SIZE);
      novus_rs_sha256(pair, 2u * MERKLE_NODE_SIZE, node);
      if (node_write(&cache, base[lvl] + j, node) != 0) {
        goto done;
      }
    }
    if (n > real) {
      /* Duplicate the last real node into the pad slot, as at the leaves. */
      if (node_read(&cache, base[lvl] + real - 1u, node) != 0) {
        goto done;
      }
      if (node_write(&cache, base[lvl] + real, node) != 0) {
        goto done;
      }
    }
  }

  /* Flush before the root is read back: the root node is a normal node
   * and may still be sitting in the cache. */
  if (cache_sync(&cache) != 0) {
    goto done;
  }
  /* The last level holds exactly one node: the root.
   *
   * A node slot is 64 bytes and the root the caller wants is the
   * 32-byte digest, so the root is read into a node-sized buffer and
   * then narrowed. Reading straight into the caller's 32-byte array
   * would write past its end by 32 bytes. */
  if (node_read(&cache, base[levels - 1u], node) != 0) {
    goto done;
  }
  memcpy(root, node, NOVUSFS_MERKLE_ROOT_LEN);

  if (persist) {
    memcpy(fs->sb.merkle_root, root, NOVUSFS_MERKLE_ROOT_LEN);
    fs->sb.merkle_height = levels;
    fs->sb.merkle_leaf_count = (UINT32)leaf_count;
    fs->sb.merkle_valid = 1u;
    if (novusfs_super_flush(fs) != 0) {
      kputs("[MRKL] WARN superblock flush failed\n");
      goto done;
    }
  }
  rc = 0;

done:
  if (databuf != NULL) { novusfs_free(databuf); }
  if (cache.buf != NULL) { novusfs_free(cache.buf); }
  return rc;
}

int novusfs_merkle_build(novusfs_fs_t *fs, UINT8 *out_root) {
  UINT8 root[NOVUSFS_MERKLE_ROOT_LEN];

  /* A build is a checkpoint: from here the home blocks are the authoritative
   * image and the log must not be replayed over them. Retire it first.
   * novusfs_wal_commit() has already applied every committed record to the home
   * blocks; the records that remain can be STALE because write_direct()
   * updates the same inodes/data later without logging them. Leaving them
   * in the ring would make the next mount replay stale bytes, change the
   * protected region behind this root's back, and report MISMATCH on an
   * image this build has just declared good. The superblock flush at the
   * end of merkle_rebuild() persists the zeroed pointers.
   *
   * The WAL region sits before merkle_start, outside the tree's leaf range,
   * so clearing it does not change any byte this build hashes. */
  novusfs_wal_discard(fs);
  if (merkle_rebuild(fs, root, 1) != 0) {
    return -1;
  }
  if (out_root != NULL) {
    memcpy(out_root, root, NOVUSFS_MERKLE_ROOT_LEN);
  }
  return 0;
}

UINT32 novusfs_merkle_verify(novusfs_fs_t *fs, UINT8 *out_root) {
  UINT8 root[NOVUSFS_MERKLE_ROOT_LEN];

  if (fs == NULL || !fs->mounted) {
    return NOVUSFS_MERKLE_UNREADABLE;
  }
  if (fs->sb.merkle_blocks == 0 || fs->sb.merkle_valid == 0) {
    return NOVUSFS_MERKLE_NOT_BUILT;
  }
  /* The flag is a prerequisite, not evidence by itself: only a successful
   * rebuild whose root matches the superblock returns MERKLE_OK below.
   * The flag alone cannot show that protected data stayed unchanged. */
  /* persist == 0: the rebuild only rewrites the Merkle region, so the
   * superblock - and with it the authoritative root and merkle_valid -
   * is untouched and can be compared against afterwards. */
  if (merkle_rebuild(fs, root, 0) != 0) {
    return NOVUSFS_MERKLE_UNREADABLE;
  }
  if (out_root != NULL) {
    memcpy(out_root, root, NOVUSFS_MERKLE_ROOT_LEN);
  }
  if (memcmp(root, fs->sb.merkle_root, NOVUSFS_MERKLE_ROOT_LEN) != 0) {
    return NOVUSFS_MERKLE_MISMATCH;
  }
  return NOVUSFS_MERKLE_OK;
}

void novusfs_merkle_invalidate(novusfs_fs_t *fs) {
  if (fs == NULL || !fs->mounted) {
    return;
  }
  /* Any protected-block mutation makes the saved digest stale; validity
   * is cleared rather than attempting an incremental path update here.
   * Later verification must rebuild and compare the complete tree. */
  /* Persisting is the caller's job - novusfs_wal_commit already flushes the
   * superblock right after this, and flushing twice per transaction
   * would double the metadata writes. */
  fs->sb.merkle_valid = 0;
}
