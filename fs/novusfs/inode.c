/**
 * Novus OS - NovusFS inode table, M2.
 *
 * The inode table is a flat array of 128-byte inodes starting at
 * inode_tbl_start. Inode numbers are 1-based (0 means "no inode") and
 * NOVUSFS_ROOT_INO is the root directory.
 *
 * Block mapping is 11 direct pointers plus a single indirect block,
 * which holds 512 further pointers: enough for the small images M2
 * creates while keeping the inode inside one 128-byte slot.
 *
 * novusfs_inode_bmap() updates the inode in place (new indirect block,
 * new data block, block counter) but does NOT write it back: the caller
 * owns the copy and persists it once the whole update is done, so a
 * single transaction never leaves a half-updated inode on disk.
 */

#include "novusfs.h"

/* Resolve an inode number to (block, byte offset) inside the table. */
static int ino_locate(novusfs_fs_t *fs, UINT32 ino, UINT64 *blk,
                      UINT64 *off) {
  UINT64 idx;
  UINT64 b;

  if (fs == NULL || !fs->mounted || ino == 0) {
    return -1;
  }
  if (ino >= fs->sb.inode_count) {
    return -1;
  }
  idx = (UINT64)ino - 1u;
  b = idx / NOVUSFS_INODES_PER_BLOCK;
  if (b >= fs->sb.inode_tbl_blocks) {
    return -1;
  }
  *blk = fs->sb.inode_tbl_start + b;
  *off = (idx % NOVUSFS_INODES_PER_BLOCK) * NOVUSFS_INODE_SIZE;
  return 0;
}

int novusfs_inode_read(novusfs_fs_t *fs, UINT32 ino, novusfs_inode_t *out) {
  UINT64 blk, off;

  if (out == NULL || ino_locate(fs, ino, &blk, &off) != 0) {
    return -1;
  }
  if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
    return -1;
  }
  memcpy(out, fs->scratch + off, sizeof(*out));
  return 0;
}

int novusfs_inode_write_tx(novusfs_fs_t *fs, const novusfs_inode_t *in,
                           UINT64 txid) {
  UINT64 blk, off;

  if (in == NULL || ino_locate(fs, in->ino, &blk, &off) != 0) {
    return -1;
  }
  if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
    return -1;
  }
  memcpy(fs->scratch + off, in, sizeof(*in));

  if (txid != 0) {
    /* Redo record: the whole inode-table block is replayed onto the
     * table when the transaction commits. */
    return novusfs_wal_log_block(fs, txid, blk, fs->scratch, NOVUSFS_BLOCK_SIZE);
  }
  return novusfs_write_block(fs, blk, fs->scratch);
}

int novusfs_inode_write(novusfs_fs_t *fs, const novusfs_inode_t *in) {
  return novusfs_inode_write_tx(fs, in, 0);
}

/* Which table block an inode lives in (needed to group a batch). */
static int ino_block_of(novusfs_fs_t *fs, UINT32 ino, UINT64 *blk) {
  UINT64 off;
  return ino_locate(fs, ino, blk, &off);
}

int novusfs_inode_write_batch(novusfs_fs_t *fs, const novusfs_inode_t *ins,
                              UINTN count, UINT64 txid) {
  UINTN i;

  if (fs == NULL || ins == NULL || count == 0) {
    return -1;
  }
  for (i = 0; i < count; i++) {
    UINT64 blk;
    UINTN j;
    UINTN k;
    int already = 0;

    /* Skip inodes whose block was already flushed by an earlier
     * iteration: they were patched together with that group. */
    for (k = 0; k < i; k++) {
      UINT64 prev;
      if (ino_block_of(fs, ins[k].ino, &prev) == 0 &&
          ino_block_of(fs, ins[i].ino, &blk) == 0 && prev == blk) {
        already = 1;
        break;
      }
    }
    if (already) {
      continue;
    }
    if (ino_block_of(fs, ins[i].ino, &blk) != 0) {
      return -1;
    }
    /* Reload the on-disk table block once per group, then emit one full
     * block image so distinct inodes sharing a block cannot overwrite
     * one another's staged updates during redo. */
    if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
      return -1;
    }
    /* Patch this inode and every inode sharing its block. */
    for (j = i; j < count; j++) {
      UINT64 jblk;
      UINT64 joff;
      if (ino_locate(fs, ins[j].ino, &jblk, &joff) == 0 && jblk == blk) {
        memcpy(fs->scratch + joff, &ins[j], sizeof(ins[j]));
      }
    }
    if (txid != 0) {
      if (novusfs_wal_log_block(fs, txid, blk, fs->scratch,
                        NOVUSFS_BLOCK_SIZE) != 0) {
        return -1;
      }
    } else if (novusfs_write_block(fs, blk, fs->scratch) != 0) {
      return -1;
    }
  }
  return 0;
}

void novusfs_inode_free(novusfs_fs_t *fs, UINT32 ino) {
  UINT64 blk, off;

  if (ino_locate(fs, ino, &blk, &off) != 0) {
    return;
  }
  if (novusfs_read_block(fs, blk, fs->scratch) != 0) {
    return;
  }
  memset(fs->scratch + off, 0, NOVUSFS_INODE_SIZE);
  (VOID)novusfs_write_block(fs, blk, fs->scratch);
}

UINT32 novusfs_inode_alloc(novusfs_fs_t *fs, UINT16 mode) {
  UINT64 b;

  if (fs == NULL || !fs->mounted) {
    return 0;
  }
  fs->alloc_err = 0u;
  /* Block-at-a-time scan: 32 inodes per read. */
  for (b = 0; b < fs->sb.inode_tbl_blocks; b++) {
    UINTN i;

    if (novusfs_read_block(fs, fs->sb.inode_tbl_start + b, fs->scratch) != 0) {
      fs->alloc_err = 1u; /* the table is not full, it is unreadable */
      return 0;
    }
    for (i = 0; i < (UINTN)NOVUSFS_INODES_PER_BLOCK; i++) {
      UINT64 off = (UINT64)i * NOVUSFS_INODE_SIZE;
      UINT32 ino = (UINT32)(b * NOVUSFS_INODES_PER_BLOCK + (UINT64)i) + 1u;
      novusfs_inode_t in;

      if (ino >= fs->sb.inode_count) {
        return 0;
      }
      memcpy(&in, fs->scratch + off, sizeof(in));
      if (in.mode == NOVUSFS_IFREE) {
        UINT8 *before;

        memset(&in, 0, sizeof(in));
        in.mode = mode;
        in.ino = ino;
        in.size = 0;
        in.nlinks = (mode == NOVUSFS_IDIR) ? 2u : 1u;
        in.blocks = 0;
        in.mtime = ++fs->mtime_counter;
        /* The table block on the medium is the only record of which inodes are
         * in use, and this allocator only ever looks for IFREE. A write that
         * fails *after part of the block landed* leaves this slot looking
         * used with nothing naming it, and no later pass clears it: every
         * failed create would burn one inode until the volume is formatted.
         * The torn slot is still recoverable here and only here - the block
         * read above is the pre-write image - so keep it and put it back when
         * the write reports a failure.
         *
         * The copy cannot live on the caller's stack (the kernel stack does
         * not hold a 4 KiB frame), so it comes from the file system's own
         * allocator, the same pool mount() takes its scratch buffers from.
         * If that allocation fails, the old behaviour is what is left. */
        before = (UINT8 *)novusfs_alloc(NOVUSFS_BLOCK_SIZE);
        if (before != NULL) {
          memcpy(before, fs->scratch, NOVUSFS_BLOCK_SIZE);
        }
        memcpy(fs->scratch + off, &in, sizeof(in));
        if (novusfs_write_block(fs, fs->sb.inode_tbl_start + b,
                                fs->scratch) != 0) {
          if (before != NULL &&
              novusfs_write_block(fs, fs->sb.inode_tbl_start + b, before) !=
                  0) {
            kputs("[NOVUSFS] inode table block left torn; a slot is lost\n");
          }
          if (before != NULL) {
            novusfs_free(before);
          }
          fs->alloc_err = 1u; /* not "table full": the write failed */
          return 0;
        }
        if (before != NULL) {
          novusfs_free(before);
        }
        return ino;
      }
    }
  }
  return 0; /* inode table full */
}

/* Zero a freshly allocated indirect block. */
static int zero_block(novusfs_fs_t *fs, UINT64 blk) {
  memset(fs->scratch, 0, NOVUSFS_BLOCK_SIZE);
  return novusfs_write_block(fs, blk, fs->scratch);
}

/* Give back a block this walk allocated and then could not name.
 *
 * The allocator sets the bitmap bit the moment it hands a block out, so a
 * data block whose pointer never reached its indirect block - or a level
 * block whose own write failed before anything pointed at it - stays marked
 * used with nothing in the file system referring to it.  On an 8 MiB volume a
 * device error at the level-block write cost one block per attempt, and an
 * inode trim cannot find it afterwards: the on-disk level block does not name
 * it yet, which is exactly why the write failed.
 *
 * Ownership rule: only blocks with no persisted reference at all are passed
 * here.  A level block that a *successful* diblk write already points at is
 * never abandoned - it is zeroed before it is linked in, so the reference
 * cannot exist while a failure is still possible. */
static UINT64 bmap_abandon(novusfs_fs_t *fs, UINT64 blk) {
  if (blk != 0u) {
    novusfs_balloc_free(fs, blk);
  }
  return 0;
}

UINT64 novusfs_inode_bmap(novusfs_fs_t *fs, novusfs_inode_t *in,
                          UINT64 lblk, int alloc) {
  UINT64 res = 0;

  if (fs == NULL || in == NULL || in->ino == 0) {
    return 0;
  }
  if (lblk < (UINT64)NOVUSFS_NDIR) {
    if (in->dblock[lblk] != 0) {
      return in->dblock[lblk];
    }
    if (!alloc) {
      return 0;
    }
    res = novusfs_balloc_alloc(fs);
    if (res == 0) {
      return 0;
    }
    /* The inode pointer is only changed in this caller-owned copy; the
     * allocator has already written its bitmap bit directly to disk.
     * A separate inode write is still needed to persist the new pointer. */
    in->dblock[lblk] = res;
    in->blocks++;
    return res;
  }

  /* Indirect and double-indirect levels. */
  {
    UINT64 dbl_base = (UINT64)NOVUSFS_NDIR + (UINT64)NOVUSFS_INDIRECT_CNT;

    /* Single indirect: lblk in [NDIR, NDIR + INDIRECT_CNT). */
    if (lblk < dbl_base) {
      UINT64 idx = lblk - (UINT64)NOVUSFS_NDIR;
      UINT64 *ent;

      if (in->iblk == 0) {
        if (!alloc) {
          return 0;
        }
        in->iblk = novusfs_balloc_alloc(fs);
        if (in->iblk == 0) {
          return 0;
        }
        if (zero_block(fs, in->iblk) != 0) {
          UINT64 lost = in->iblk;

          in->iblk = 0;
          return bmap_abandon(fs, lost);
        }
        /* The indirect block is initialized eagerly, before its eventual
         * inode-table update; later pointer edits also write this block directly.
         * Zeroing makes absent entries read as holes, not stale block numbers. */
        in->blocks++;
      }
      if (novusfs_read_block(fs, in->iblk, fs->scratch) != 0) {
        return 0;
      }
      ent = (UINT64 *)(VOID *)(fs->scratch + idx * 8u);
      if (*ent != 0) {
        return *ent;
      }
      if (!alloc) {
        return 0;
      }
      res = novusfs_balloc_alloc(fs);
      if (res == 0) {
        return 0;
      }
      /* novusfs_balloc_alloc() clobbers fs->scratch, so re-read the
       * indirect block before patching its entry. */
      if (novusfs_read_block(fs, in->iblk, fs->scratch) != 0) {
        return bmap_abandon(fs, res);
      }
      ent = (UINT64 *)(VOID *)(fs->scratch + idx * 8u);
      *ent = res;
      if (novusfs_write_block(fs, in->iblk, fs->scratch) != 0) {
        return bmap_abandon(fs, res);
      }
      in->blocks++;
      return res;
    }

    /* Double indirect: each L1 block points to INDIRECT_CNT L2 blocks, each
     * L2 to INDIRECT_CNT data blocks. Supports files far larger than the
     * single-indirect ceiling so the system partition can hold multi-MB
     * assets (fonts, ...). */
    {
      UINT64 rel = lblk - dbl_base;
      UINT64 l1 = rel / (UINT64)NOVUSFS_INDIRECT_CNT;
      UINT64 l2 = rel % (UINT64)NOVUSFS_INDIRECT_CNT;
      UINT64 l1blk;

      if (l1 >= (UINT64)NOVUSFS_INDIRECT_CNT) {
        return 0; /* file too large */
      }
      if (in->diblk == 0) {
        if (!alloc) {
          return 0;
        }
        in->diblk = novusfs_balloc_alloc(fs);
        if (in->diblk == 0) {
          return 0;
        }
        if (zero_block(fs, in->diblk) != 0) {
          UINT64 lost = in->diblk;

          in->diblk = 0;
          return bmap_abandon(fs, lost);
        }
        in->blocks++;
      }
      if (novusfs_read_block(fs, in->diblk, fs->scratch) != 0) {
        return 0;
      }
      {
        UINT64 *e1 = (UINT64 *)(VOID *)(fs->scratch + l1 * 8u);
        if (*e1 == 0) {
          UINT64 new_l1;

          if (!alloc) {
            return 0;
          }
          new_l1 = novusfs_balloc_alloc(fs);
          if (new_l1 == 0) {
            return 0;
          }
          /* Zero the new level before anything points at it: a level block
           * that a *persisted* diblk already names cannot be given back if a
           * later step fails, so the zeroing - the step that can fail - runs
           * first. */
          if (zero_block(fs, new_l1) != 0) {
            return bmap_abandon(fs, new_l1);
          }
          /* balloc() clobbered fs->scratch, so re-read the diblk before
           * patching its L1 pointer and persisting it. */
          if (novusfs_read_block(fs, in->diblk, fs->scratch) != 0) {
            return bmap_abandon(fs, new_l1);
          }
          e1 = (UINT64 *)(VOID *)(fs->scratch + l1 * 8u);
          *e1 = new_l1;
          if (novusfs_write_block(fs, in->diblk, fs->scratch) != 0) {
            return bmap_abandon(fs, new_l1);
          }
          in->blocks++;
          l1blk = new_l1;
        } else {
          l1blk = *e1;
        }
      }
      if (novusfs_read_block(fs, l1blk, fs->scratch) != 0) {
        return 0;
      }
      {
        UINT64 *e2 = (UINT64 *)(VOID *)(fs->scratch + l2 * 8u);
        if (*e2 != 0) {
          return *e2;
        }
        if (!alloc) {
          return 0;
        }
        res = novusfs_balloc_alloc(fs);
        if (res == 0) {
          return 0;
        }
        /* balloc() clobbered fs->scratch, so re-read the L2 block before
         * patching its data pointer and persisting it. */
        if (novusfs_read_block(fs, l1blk, fs->scratch) != 0) {
          return bmap_abandon(fs, res);
        }
        e2 = (UINT64 *)(VOID *)(fs->scratch + l2 * 8u);
        *e2 = res;
        if (novusfs_write_block(fs, l1blk, fs->scratch) != 0) {
          return bmap_abandon(fs, res);
        }
        in->blocks++;
        return res;
      }
    }
  }
}

/* Take one logical block back out of `in`'s mapping.
 *
 * A request that maps a block and then fails before its record commits leaves
 * that block named by a level block which went straight to the medium. The
 * rollback trims from the file's old end on, so a block mapped *inside* the
 * file - the first block of a hole being filled - is invisible to it: the file
 * keeps reading the block a freed-but-still-stale medium holds there, and the
 * block stays marked used for good. This is the undo for exactly that pointer.
 *
 * The pointer is cleared first and the block returned second: a crash in
 * between leaves a free block with no name (a leak, which the volume tolerates)
 * rather than a name pointing at a block the bitmap can hand to another file.
 *
 * Returns 1 when a block was released, 0 when the logical block was already a
 * hole or the level block could not be read/written. */
UINT32 novusfs_inode_unmap(novusfs_fs_t *fs, novusfs_inode_t *in,
                           UINT64 lblk) {
  const UINT64 base1 = (UINT64)NOVUSFS_NDIR;
  const UINT64 base2 = base1 + (UINT64)NOVUSFS_INDIRECT_CNT;
  UINT64 blk;

  if (fs == NULL || in == NULL || in->ino == 0u) {
    return 0;
  }
  if (lblk < base1) {
    blk = in->dblock[lblk];
    if (blk == 0u) {
      return 0;
    }
    in->dblock[lblk] = 0;
    novusfs_balloc_free(fs, blk);
    in->blocks = in->blocks != 0u ? in->blocks - 1u : 0u;
    return 1;
  }
  if (lblk < base2) {
    UINT64 *ent;

    if (in->iblk == 0u) {
      return 0;
    }
    if (novusfs_read_block(fs, in->iblk, fs->scratch) != 0) {
      return 0;
    }
    ent = (UINT64 *)(VOID *)(fs->scratch + (lblk - base1) * 8u);
    blk = *ent;
    if (blk == 0u) {
      return 0;
    }
    *ent = 0;
    if (novusfs_write_block(fs, in->iblk, fs->scratch) != 0) {
      return 0; /* the name is still there; give nothing back */
    }
    novusfs_balloc_free(fs, blk);
    in->blocks = in->blocks != 0u ? in->blocks - 1u : 0u;
    return 1;
  }
  {
    UINT64 rel = lblk - base2;
    UINT64 l1 = rel / (UINT64)NOVUSFS_INDIRECT_CNT;
    UINT64 l2 = rel % (UINT64)NOVUSFS_INDIRECT_CNT;
    UINT64 l1blk;
    UINT64 *ent;

    if (l1 >= (UINT64)NOVUSFS_INDIRECT_CNT || in->diblk == 0u) {
      return 0;
    }
    if (novusfs_read_block(fs, in->diblk, fs->scratch) != 0) {
      return 0;
    }
    l1blk = *(UINT64 *)(VOID *)(fs->scratch + l1 * 8u);
    if (l1blk == 0u) {
      return 0;
    }
    if (novusfs_read_block(fs, l1blk, fs->scratch) != 0) {
      return 0;
    }
    ent = (UINT64 *)(VOID *)(fs->scratch + l2 * 8u);
    blk = *ent;
    if (blk == 0u) {
      return 0;
    }
    *ent = 0;
    if (novusfs_write_block(fs, l1blk, fs->scratch) != 0) {
      return 0;
    }
    novusfs_balloc_free(fs, blk);
    in->blocks = in->blocks != 0u ? in->blocks - 1u : 0u;
    return 1;
  }
}

/* Free a pointer block and every data block it names. Used when a whole
 * indirect level falls outside the new end of the file. */
static UINT32 drop_pointer_block(novusfs_fs_t *fs, UINT64 blk) {
  UINT64 *ent = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);
  UINT32 dropped = 0;

  if (ent == NULL) {
    return 0; /* leak a few blocks rather than free somebody else's */
  }
  if (novusfs_read_block(fs, blk, ent) == 0) {
    for (UINT32 i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
      if (ent[i] != 0u) {
        novusfs_balloc_free(fs, ent[i]);
        dropped++;
      }
    }
  }
  kfree(ent);
  novusfs_balloc_free(fs, blk);
  return dropped + 1u;
}

UINT32 novusfs_inode_trim(novusfs_fs_t *fs, novusfs_inode_t *in,
                          UINT64 keep_lblks) {
  const UINT64 base1 = (UINT64)NOVUSFS_NDIR;
  const UINT64 base2 = base1 + (UINT64)NOVUSFS_INDIRECT_CNT;
  const UINT64 limit = base2 + (UINT64)NOVUSFS_INDIRECT_CNT *
                                  (UINT64)NOVUSFS_INDIRECT_CNT;
  UINT32 dropped = 0;

  if (fs == NULL || in == NULL || in->ino == 0u) {
    return 0;
  }
  if (keep_lblks >= limit) {
    return 0; /* nothing past the largest block this inode can reach */
  }

  /* Direct pointers: the simple case, one block each. */
  for (UINT64 i = keep_lblks; i < (UINT64)NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u) {
      novusfs_balloc_free(fs, in->dblock[i]);
      in->dblock[i] = 0;
      dropped++;
    }
  }

  /* Single indirect. Entries below the new end stay; the block itself only
   * goes once no pointer is left, so a file trimmed inside this range keeps
   * using it. */
  if (in->iblk != 0u && keep_lblks < base2) {
    UINT64 *ent = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);

    if (ent != NULL) {
      if (novusfs_read_block(fs, in->iblk, ent) == 0) {
        UINT64 keep_in = keep_lblks > base1 ? keep_lblks - base1 : 0u;
        UINT32 live = 0;

        for (UINT32 i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
          if ((UINT64)i < keep_in) {
            if (ent[i] != 0u) {
              live = 1;
            }
            continue;
          }
          if (ent[i] != 0u) {
            novusfs_balloc_free(fs, ent[i]);
            ent[i] = 0;
            dropped++;
          }
        }
        if (live != 0u) {
          (VOID)novusfs_write_block(fs, in->iblk, ent);
        } else {
          novusfs_balloc_free(fs, in->iblk);
          in->iblk = 0;
          dropped++;
        }
      }
      kfree(ent);
    }
  }

  /* Double indirect: one L1 block per 512 logical blocks, each holding 512
   * data pointers. Drop the data pointers first so a whole L1 block can be
   * released when its range is entirely past the new end. */
  if (in->diblk != 0u && keep_lblks < limit) {
    UINT64 *e1 = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);

    if (e1 != NULL) {
      if (novusfs_read_block(fs, in->diblk, e1) == 0) {
        UINT32 live = 0;

        for (UINT32 i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
          UINT64 first = base2 + (UINT64)i * (UINT64)NOVUSFS_INDIRECT_CNT;
          UINT64 keep_in = 0;

          if (e1[i] == 0u) {
            continue;
          }
          if (keep_lblks > first) {
            keep_in = keep_lblks - first;
            if (keep_in > (UINT64)NOVUSFS_INDIRECT_CNT) {
              keep_in = (UINT64)NOVUSFS_INDIRECT_CNT;
            }
          }
          if (keep_in == (UINT64)NOVUSFS_INDIRECT_CNT) {
            live = 1; /* untouched */
            continue;
          }
          if (keep_in == 0u) {
            dropped += drop_pointer_block(fs, e1[i]);
            e1[i] = 0;
            continue;
          }
          {
            UINT64 *l2 = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);

            if (l2 != NULL && novusfs_read_block(fs, e1[i], l2) == 0) {
              UINT32 still = 0;

              for (UINT32 j = 0; j < NOVUSFS_INDIRECT_CNT; j++) {
                if ((UINT64)j < keep_in) {
                  if (l2[j] != 0u) {
                    still = 1;
                  }
                  continue;
                }
                if (l2[j] != 0u) {
                  novusfs_balloc_free(fs, l2[j]);
                  l2[j] = 0;
                  dropped++;
                }
              }
              if (still != 0u) {
                (VOID)novusfs_write_block(fs, e1[i], l2);
                live = 1;
              } else {
                novusfs_balloc_free(fs, e1[i]);
                e1[i] = 0;
                dropped++;
              }
            } else {
              live = 1; /* unreadable: leave the mapping alone */
            }
            kfree(l2);
          }
        }
        if (live != 0u) {
          (VOID)novusfs_write_block(fs, in->diblk, e1);
        } else {
          novusfs_balloc_free(fs, in->diblk);
          in->diblk = 0;
          dropped++;
        }
      }
      kfree(e1);
    }
  }

  in->blocks = in->blocks >= dropped ? in->blocks - dropped : 0u;
  return dropped;
}
