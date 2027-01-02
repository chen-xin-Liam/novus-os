/**
 * Novus OS - NovusFS high level API and self test, M2.
 *
 * This is the layer that owns transaction boundaries. Lower layers only
 * stage changes: directory calls update an in-memory inode and log
 * their data blocks, and this layer decides when a set of changes
 * becomes one transaction and gets committed (README 4.2.1).
 *
 * Write path of a file update, in order:
 *   1. novusfs_wal_begin()                     open a transaction
 *   2. novusfs_wal_log_block() per data block  redo record, before the block
 *                                      is touched on disk
 *   3. novusfs_inode_write_tx()        log the inode-table block that
 *                                      carries the new size
 *   4. novusfs_wal_commit()                    commit marker, then apply every
 *                                      record of the transaction
 *
 * Nothing writes to the data area before step 4, so an interrupted
 * update either is fully recorded (and replayed on the next mount) or
 * leaves no trace at all.
 */

#include "novusfs.h"
#include "heap.h"
#include "errno.h"

/* Ramdisk the selftest formats: 4 MiB, comfortably above the metadata
 * floor and cheap to allocate from the PMM. */
#define NOVUSFS_TEST_DISK_BYTES (4ULL * 1024ULL * 1024ULL)

/* The single mounted instance. */
static novusfs_fs_t g_novusfs;
static novusfs_fs_t *g_root_fs;
/* A live root is mounted but not persistent: adopting it must not make
 * session_init() demand an account on installation media. Only a NovusFS
 * partition found on a real disk sets this flag. */
static int g_root_persistent;

novusfs_fs_t *novusfs_get(void) {
  if (!g_novusfs.mounted) {
    return NULL;
  }
  return &g_novusfs;
}

novusfs_fs_t *novusfs_root(void) {
  if (g_root_fs != NULL && g_root_fs->mounted) {
    return g_root_fs;
  }
  return novusfs_get();
}

int novusfs_root_persistent(void) {
  return g_root_persistent && g_root_fs != NULL && g_root_fs->mounted;
}

void novusfs_set_root(novusfs_fs_t *fs) {
  if (g_root_fs == NULL && fs != NULL && fs->mounted) {
    g_root_fs = fs;
    g_root_persistent = 0;
  }
}

void novusfs_set_root_persistent(novusfs_fs_t *fs) {
  if (g_root_fs == NULL && fs != NULL && fs->mounted) {
    g_root_fs = fs;
  }
  if (g_root_fs != NULL && g_root_fs == fs) {
    g_root_persistent = 1;
  }
}

/* ------------------------------------------------------------------ */
/* Small console helpers (no libc)                                     */
/* ------------------------------------------------------------------ */

/* This file is also compiled for the host-side mkfsnovus tool, which links
 * without kmain.c and therefore has no kernel kputs_dec(); the local
 * formatter carries its own name so it cannot shadow the kernel-wide one
 * declared in kernel.h. */
static void nvfs_put_dec(UINT64 v) {
  char buf[24];
  UINTN pos = 23;

  buf[23] = '\0';
  if (v == 0) {
    kputs("0");
    return;
  }
  while (v > 0 && pos > 0) {
    buf[--pos] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  kputs(buf + pos);
}

static int streq(const char *a, const char *b) {
  UINTN i = 0;

  if (a == NULL || b == NULL) {
    return 0;
  }
  for (;; i++) {
    if (a[i] != b[i]) {
      return 0;
    }
    if (a[i] == '\0') {
      return 1;
    }
  }
}

/* ------------------------------------------------------------------ */
/* Format and mount                                                    */
/* ------------------------------------------------------------------ */

int novusfs_format(novusfs_fs_t *fs, blkdev_t *dev) {
  novusfs_inode_t root;
  UINT32 ino;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  if (novusfs_format_layout(fs, dev) != 0) {
    return -1;
  }

  /* Root directory. Written straight through (txid == 0): the ring is
   * empty at this point and there is nothing to protect yet. */
  ino = novusfs_inode_alloc(fs, NOVUSFS_IDIR);
  if (ino == 0) {
    kputs("[NOVS] ERROR root inode allocation failed\n");
    goto failed;
  }
  if (novusfs_inode_read(fs, ino, &root) != 0) {
    goto failed;
  }
  if (novusfs_dir_init(fs, &root, ino, 0) != 0) {
    kputs("[NOVS] ERROR root directory init failed\n");
    goto failed;
  }
  if (novusfs_inode_write(fs, &root) != 0) {
    goto failed;
  }
  fs->sb.root_inode = ino;
  /* Seed the standard root tree before the superblock is flushed. All
   * directory and metadata writes go through the same code path on the host
   * image builder, on a freshly installed disk and on the selftest ramdisk. */
  if (novusfs_seed_root(fs) != 0) {
    kputs("[NOVS] ERROR root layout seed failed\n");
    goto failed;
  }
  if (novusfs_super_flush(fs) != 0) {
    goto failed;
  }
  return 0;

failed:
  /* format_layout() already allocated the scratch buffers and marked the
   * volume mounted. Leaving that behind at -1 hands the caller a struct that
   * still owns 16 KiB of heap, and a later mount() on it would fail as
   * "still mounted" instead of saying what really happened. */
  novusfs_unmount(fs);
  return -1;
}

int novusfs_mount(novusfs_fs_t *fs, blkdev_t *dev) {
  UINT64 replayed;

  if (novusfs_super_read(fs, dev) != 0) {
    return -1;
  }
  /* Recovery uses the geometry and ring pointers selected from the
   * superblock; Merkle verification is a separate API, not done here.
   * This keeps log recovery independent of the caller's integrity policy. */
  replayed = novusfs_wal_recover(fs);
  if (fs->wal_corrupt) {
    kputs("[NOVS] ERROR WAL recovery failed, mount refused\n");
    novusfs_unmount(fs);
    return -1;
  }
  if (replayed != 0) {
    kputs("[NOVS] wal: replayed ");
    nvfs_put_dec(replayed);
    kputs(" entries\n");
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Creation                                                            */
/* ------------------------------------------------------------------ */

UINT32 novusfs_creat(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  novusfs_inode_t pdin;
  UINT32 ino;
  UINT64 txid;

  if (fs == NULL || !fs->mounted || name == NULL || name[0] == '\0') {
    return 0;
  }
  /* One name, one entry. dir_add() happily appends a second record for a name
   * that is already there, and a lookup that hit a read error answers 0 just
   * like "absent" - so every caller that checks first and then creates was one
   * bad read away from a directory holding two entries for one name: the first
   * inode became unreachable, and unlink() cleared only the second, leaving the
   * name resolving after a "successful" rm. The walk is repeated here, where it
   * cannot be skipped, and a failed walk refuses the create instead of
   * claiming the name is free. */
  fs->lookup_err = 0u;
  if (novusfs_dir_lookup(fs, dir_ino, name) != 0u) {
    kputs("[NOVS] creat: name already exists\n");
    return 0;
  }
  if (fs->lookup_err != 0u) {
    kputs("[NOVS] creat: directory unreadable, refusing to create\n");
    return 0;
  }
  ino = novusfs_inode_alloc(fs, NOVUSFS_IFILE);
  if (ino == 0) {
    /* Two different failures used to share one message here, and "no free
     * inode" was the one that was printed even when the medium refused the
     * write: the volume claimed it was full while it had hundreds of inodes
     * to give. Say what actually happened. */
    kputs(fs->alloc_err != 0u
              ? "[NOVS] creat: inode table write failed (device error)\n"
              : "[NOVS] creat: no free inode\n");
    return 0;
  }
  if (novusfs_inode_read(fs, dir_ino, &pdin) != 0) {
    kputs("[NOVS] creat: parent inode unreadable\n");
    /* The inode was already marked in use on disk by inode_alloc: leaving it
     * behind burns one inode per failed create, and nothing ever names it
     * again. */
    novusfs_inode_free(fs, ino);
    return 0;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0) {
    kputs("[NOVS] creat: novusfs_wal_begin refused\n");
    novusfs_inode_free(fs, ino);
    return 0;
  }
  if (novusfs_dir_add(fs, &pdin, name, ino, txid) != 0 ||
      novusfs_inode_write_tx(fs, &pdin, txid) != 0) {
    kputs("[NOVS] creat: dir_add failed\n");
    novusfs_wal_abort(fs, txid);
    novusfs_inode_free(fs, ino);
    return 0;
  }
  if (novusfs_wal_commit(fs, txid) != 0) {
    kputs("[NOVS] creat: novusfs_wal_commit failed\n");
    return 0;
  }
  return ino;
}

/* Return an inode's data blocks to the free bitmap. The bitmap block used
 * by balloc_free is private to the allocator, so indirect lists are copied
 * into a temporary buffer instead of sharing fs->scratch. */
static void novusfs_free_inode_blocks(novusfs_fs_t *fs,
                                      const novusfs_inode_t *in) {
  UINT64 *l1;
  UINT32  i;
  UINT32  j;

  if (in == NULL) {
    return;
  }
  for (i = 0u; i < NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u) {
      novusfs_balloc_free(fs, in->dblock[i]);
    }
  }
  l1 = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);
  if (l1 == NULL) {
    return; /* leak blocks rather than free the wrong ones */
  }
  if (in->iblk != 0u &&
      novusfs_read_block(fs, in->iblk, l1) == 0) {
    for (i = 0u; i < NOVUSFS_INDIRECT_CNT; i++) {
      if (l1[i] != 0u) {
        novusfs_balloc_free(fs, l1[i]);
      }
    }
    novusfs_balloc_free(fs, in->iblk);
  }
  if (in->diblk != 0u &&
      novusfs_read_block(fs, in->diblk, l1) == 0) {
    UINT64 *list = (UINT64 *)kmalloc(NOVUSFS_BLOCK_SIZE);

    if (list != NULL) {
      memcpy(list, l1, NOVUSFS_BLOCK_SIZE);
      for (i = 0u; i < NOVUSFS_INDIRECT_CNT; i++) {
        if (list[i] == 0u ||
            novusfs_read_block(fs, list[i], l1) != 0) {
          continue;
        }
        for (j = 0u; j < NOVUSFS_INDIRECT_CNT; j++) {
          if (l1[j] != 0u) {
            novusfs_balloc_free(fs, l1[j]);
          }
        }
        novusfs_balloc_free(fs, list[i]);
      }
      kfree(list);
    }
    novusfs_balloc_free(fs, in->diblk);
  }
  kfree(l1);
}

#define NOVUSFS_SYMLINK_MAX 255u
static INT64 write_data(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                        const void *data, UINT64 len, int replace_tail);

/* Drop an inode that was allocated for a create that never got its directory
 * entry committed: return its data blocks and then the inode itself. */
static void novusfs_release_unlinked(novusfs_fs_t *fs, UINT32 ino) {
  novusfs_inode_t in;

  if (novusfs_inode_read(fs, ino, &in) == 0) {
    novusfs_free_inode_blocks(fs, &in);
  }
  novusfs_inode_free(fs, ino);
}

int novusfs_symlink(novusfs_fs_t *fs, UINT32 dir_ino, const char *name,
                    const char *target) {
  novusfs_inode_t pdin;
  UINT32 ino;
  UINTN tlen = 0u;
  UINT64 txid;
  INT64 wr;

  if (fs == NULL || !fs->mounted || name == NULL || name[0] == '\0' ||
      target == NULL || target[0] == '\0' ||
      (name[0] == 46 && (name[1] == 0 ||
                         (name[1] == 46 && name[2] == 0)))) {
    return -1;
  }
  while (target[tlen] != '\0') {
    if (tlen >= NOVUSFS_SYMLINK_MAX) {
      return -1;
    }
    tlen++;
  }
  if (novusfs_inode_read(fs, dir_ino, &pdin) != 0 ||
      pdin.mode != NOVUSFS_IDIR) {
    return -1;
  }
  fs->lookup_err = 0u;
  if (novusfs_dir_lookup(fs, dir_ino, name) != 0u || fs->lookup_err != 0u) {
    return -1;
  }
  ino = novusfs_inode_alloc(fs, NOVUSFS_ILNK);
  if (ino == 0u) {
    return -1;
  }
  wr = write_data(fs, ino, 0, target, (UINT64)tlen, 1);
  if (wr != (INT64)tlen) {
    novusfs_release_unlinked(fs, ino);
    return -1;
  }
  if (novusfs_inode_read(fs, dir_ino, &pdin) != 0 ||
      pdin.mode != NOVUSFS_IDIR) {
    novusfs_release_unlinked(fs, ino);
    return -1;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0u) {
    novusfs_release_unlinked(fs, ino);
    return -1;
  }
  if (novusfs_dir_add(fs, &pdin, name, ino, txid) != 0 ||
      novusfs_inode_write_tx(fs, &pdin, txid) != 0 ||
      novusfs_wal_commit(fs, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    novusfs_release_unlinked(fs, ino);
    return -1;
  }
  return 0;
}

int novusfs_readlink(novusfs_fs_t *fs, UINT32 ino, char *buf, UINT32 cap) {
  novusfs_inode_t in;
  INT64 n;

  if (fs == NULL || !fs->mounted || buf == NULL || cap == 0u) {
    return -1;
  }
  if (novusfs_inode_read(fs, ino, &in) != 0 || in.mode != NOVUSFS_ILNK) {
    return -1;
  }
  if ((UINT64)cap > (UINT64)in.size) {
    cap = in.size;
  }
  if (cap == 0u) {
    return 0;
  }
  n = novusfs_read(fs, ino, 0, buf, cap);
  if (n < 0 || n > (INT64)cap) {
    return -1;
  }
  return (int)n;
}

/* Remove one name from a directory. The change goes through the write
 * ahead log like every other metadata change, so a power cut leaves the
 * directory as it was. */
int novusfs_unlink(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  novusfs_inode_t din;
  novusfs_inode_t target;
  UINT32          ino;
  UINT64          txid;

  if (fs == NULL || !fs->mounted || name == NULL) {
    return -1;
  }
  if (novusfs_inode_read(fs, dir_ino, &din) != 0) {
    return -1;
  }
  ino = novusfs_dir_lookup(fs, dir_ino, name);
  if (ino == 0u || novusfs_inode_read(fs, ino, &target) != 0) {
    return -1;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0u) {
    return -1;
  }
  if (novusfs_dir_remove(fs, &din, name, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    return -1;
  }
  /* The name is about to disappear, so the inode and its blocks have to go
   * in the same commit.  Releasing them after the commit left a window
   * where a power cut kept the name gone but the data block still marked
   * used (a leak), or worse, the other way round when the release itself
   * failed.  A file with more than one name keeps its blocks: drop one link
   * and keep the inode. */
  {
    novusfs_inode_t ins[2];
    UINTN           n = 0;

    ins[n++] = din;
    if (target.nlinks > 1u && target.mode != NOVUSFS_IDIR) {
      target.nlinks--;
      ins[n++] = target;
    } else {
      novusfs_free_inode_blocks(fs, &target);
      memset(&target, 0, sizeof(target));
      target.ino = ino;
      ins[n++] = target;
    }
    if (novusfs_inode_write_batch(fs, ins, n, txid) != 0) {
      novusfs_wal_abort(fs, txid);
      return -1;
    }
  }
  return novusfs_wal_commit(fs, txid);
}

/* True when `dir` is `ancestor` itself or sits below it. rename() has to ask
 * before it moves a directory: putting a directory inside its own subtree
 * makes ".." point back into the loop, and every later lookup that climbs to
 * the root - ".." from the moved directory, a path that walks through it -
 * either spins or lands in the wrong place. The walk is bounded, so a volume
 * that already carries a loop cannot hang the caller. */
static int dir_within(novusfs_fs_t *fs, UINT32 ancestor, UINT32 dir) {
  UINT32 cur = dir;
  UINT32 hops = 0;

  while (cur != 0u && hops++ < fs->sb.inode_count) {
    UINT32 up;

    if (cur == ancestor) {
      return 1;
    }
    if (cur == NOVUSFS_ROOT_INO) {
      return 0;
    }
    up = novusfs_dir_lookup(fs, cur, "..");
    if (up == 0u || up == cur) {
      return 1; /* broken parent chain: refuse the move */
    }
    cur = up;
  }
  return 1; /* a valid chain reaches root within the inode count */
}

int novusfs_link(novusfs_fs_t *fs, UINT32 ino, UINT32 dir, const char *name) {
  novusfs_inode_t ins[2];
  UINT64 txid;

  if (fs == NULL || !fs->mounted || name == NULL || name[0] == 0 ||
      (name[0] == 46 && (name[1] == 0 || (name[1] == 46 && name[2] == 0))) ||
      novusfs_inode_read(fs, dir, &ins[0]) != 0 || ins[0].mode != NOVUSFS_IDIR ||
      novusfs_inode_read(fs, ino, &ins[1]) != 0 || ins[1].mode != NOVUSFS_IFILE ||
      ins[1].nlinks == 0 || ins[1].nlinks == ~(UINT32)0) return -1;
  txid = novusfs_wal_begin(fs);
  if (txid == 0) return -1;
  ins[1].nlinks++;
  if (novusfs_dir_add(fs, &ins[0], name, ino, txid) != 0 ||
      novusfs_inode_write_batch(fs, ins, 2, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    return -1;
  }
  return novusfs_wal_commit(fs, txid);
}

int novusfs_rename(novusfs_fs_t *fs, UINT32 old_dir, const char *old_name,
                   UINT32 new_dir, const char *new_name) {
  novusfs_inode_t odin;
  novusfs_inode_t ndin;
  novusfs_inode_t src;
  UINT64          txid;
  UINT32          ino;
  UINT32          done_ino;

  if (fs == NULL || !fs->mounted || old_name == NULL || new_name == NULL) {
    return -1;
  }
  fs->lookup_err = 0u;
  ino = novusfs_dir_lookup(fs, old_dir, old_name);
  if (ino == 0u) {
    if (fs->lookup_err != 0u) {
      kputs("[NOVS] rename: source directory unreadable, refusing\n");
    }
    return -1; /* source does not exist, or its directory could not be read */
  }
  /* Renaming a name onto itself is a no-op, not "remove and re-add": the
   * removal below would free the only inode that still owns the data. */
  if (old_dir == new_dir && streq(old_name, new_name)) {
    return 0;
  }
  if (novusfs_inode_read(fs, ino, &src) != 0) {
    return -1;
  }
  /* A directory may not move into its own subtree. Refusing here is the only
   * point where the tree can still be kept a tree: the entry move below is
   * already committed by the time ".." would show the loop. */
  if (src.mode == NOVUSFS_IDIR && dir_within(fs, ino, new_dir)) {
    return -1;
  }

  /* The write-ahead log records a given block at most once per
   * transaction (fs/novusfs/dir.c). Adding the new name and removing the
   * old one can both touch the same directory block, so running them in
   * one transaction would collapse the two edits into one record and lose
   * one of them. Each edit therefore gets its own transaction. A crash
   * between them leaves the file under both names - recoverable - rather
   * than losing it. */

  /* Step 1: if the destination already exists, remove it first. Replacing a
   * file this way takes away its last name, so its inode and every block it
   * names have to go back to the bitmaps right after the entry is gone:
   * otherwise "write the new copy to a temp name, rename it over the real
   * file" - the atomic-replace pattern every updater uses - leaks the whole
   * old file on every single update, and on an 8 MiB system volume a few
   * updates fill it with blocks nothing can name any more.
   *
   * A directory is never overwritten: its subtree would be orphaned with no
   * way to reach it. The usual caller contract (EEXIST/ENOTEMPTY) is to fail
   * the rename instead. */
  /* "No destination" and "the destination directory could not be read" are the
   * same answer from dir_lookup(). Taking the second one as "the name is free"
   * is how the atomic-replace pattern ("write a temp name, rename it over the
   * real file") produced a second entry for the real name: the removal below
   * was skipped, the new name was appended on top, and the rename reported
   * success with the old file unreachable but still holding its blocks. A
   * transient read error is enough, and nothing has been written yet at this
   * point, so refuse and leave the tree as it was. dir_add() refuses the
   * duplicate as well; this check is what keeps the *destination* from being
   * deleted first. */
  fs->lookup_err = 0u;
  done_ino = novusfs_dir_lookup(fs, new_dir, new_name);
  if (fs->lookup_err != 0u) {
    kputs("[NOVS] rename: target directory unreadable, refusing\n");
    return -1;
  }

  if (done_ino == ino) return 0; /* two names for the same file */
  if (done_ino != 0u) {
    novusfs_inode_t victim;
    if (novusfs_inode_read(fs, done_ino, &victim) != 0 ||
        victim.mode == NOVUSFS_IDIR || src.mode == NOVUSFS_IDIR ||
        novusfs_unlink(fs, new_dir, new_name) != 0) return -1;
  }

  /* Step 2: add the new name. */
  if (novusfs_inode_read(fs, new_dir, &ndin) != 0) {
    return -1;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0u) {
    return -1;
  }
  if (novusfs_dir_add(fs, &ndin, new_name, ino, txid) != 0 ||
      novusfs_inode_write_tx(fs, &ndin, txid) != 0 ||
      novusfs_wal_commit(fs, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    return -1;
  }

  /* Step 3: remove the old name. */
  if (novusfs_inode_read(fs, old_dir, &odin) != 0) {
    return -1;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0u) {
    return -1;
  }
  if (novusfs_dir_remove(fs, &odin, old_name, txid) != 0 ||
      novusfs_inode_write_tx(fs, &odin, txid) != 0 ||
      novusfs_wal_commit(fs, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    return -1;
  }

  /* Step 4: a directory that changed parent carries two stale facts. Its own
   * ".." still names the old parent, so ".." from inside it walks into the
   * wrong tree; and the two parents' link counts no longer match how many
   * directories hang below them (mkdir added one to the parent's count, so a
   * move has to take one off the old parent and give one to the new one).
   * Leaving them was invisible until someone actually moved a directory. */
  if (src.mode == NOVUSFS_IDIR && old_dir != new_dir) {
    if (novusfs_inode_read(fs, ino, &src) != 0 ||
        novusfs_inode_read(fs, old_dir, &odin) != 0 ||
        novusfs_inode_read(fs, new_dir, &ndin) != 0) {
      return -1;
    }
    txid = novusfs_wal_begin(fs);
    if (txid == 0u) {
      return -1;
    }
    if (novusfs_dir_set_parent(fs, &src, new_dir, txid) != 0 ||
        novusfs_inode_write_tx(fs, &src, txid) != 0) {
      novusfs_wal_abort(fs, txid);
      return -1;
    }
    if (novusfs_wal_commit(fs, txid) != 0) {
      return -1;
    }
    if (odin.nlinks > 0u) {
      odin.nlinks--;
    }
    ndin.nlinks++;
    /* Both parents usually live in one inode-table block, so they have to be
     * written as one batch: two records for one block would let the second
     * overwrite the first at replay time. */
    {
      novusfs_inode_t batch[2];

      batch[0] = odin;
      batch[1] = ndin;
      txid = novusfs_wal_begin(fs);
      if (txid == 0u) {
        return -1;
      }
      if (novusfs_inode_write_batch(fs, batch, 2, txid) != 0 ||
          novusfs_wal_commit(fs, txid) != 0) {
        novusfs_wal_abort(fs, txid);
        return -1;
      }
    }
  }
  return 0;
}

UINT32 novusfs_mkdir(novusfs_fs_t *fs, UINT32 dir_ino, const char *name) {
  novusfs_inode_t pdin;
  novusfs_inode_t ndin;
  novusfs_inode_t batch[2];
  UINT32 ino;
  UINT64 txid;

  if (fs == NULL || !fs->mounted || name == NULL || name[0] == '\0') {
    return 0;
  }
  /* Same rule as creat(): the entry layer accepts duplicates, so the decision
   * not to make one has to be taken here. A second "d" would hide the first
   * directory with all of its contents, and rmdir would remove only the empty
   * one - the tree would look like it refused to go away. */
  fs->lookup_err = 0u;
  if (novusfs_dir_lookup(fs, dir_ino, name) != 0u) {
    kputs("[NOVS] mkdir: name already exists\n");
    return 0;
  }
  if (fs->lookup_err != 0u) {
    kputs("[NOVS] mkdir: directory unreadable, refusing to create\n");
    return 0;
  }
  ino = novusfs_inode_alloc(fs, NOVUSFS_IDIR);
  if (ino == 0) {
    kputs(fs->alloc_err != 0u
              ? "[NOVS] mkdir: inode table write failed (device error)\n"
              : "[NOVS] mkdir: no free inode\n");
    return 0;
  }
  if (novusfs_inode_read(fs, ino, &ndin) != 0) {
    kputs("[NOVS] mkdir: new inode unreadable\n");
    novusfs_inode_free(fs, ino);
    return 0;
  }
  if (novusfs_inode_read(fs, dir_ino, &pdin) != 0) {
    kputs("[NOVS] mkdir: parent inode unreadable\n");
    novusfs_inode_free(fs, ino);
    return 0;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0) {
    kputs("[NOVS] mkdir: novusfs_wal_begin refused\n");
    novusfs_inode_free(fs, ino);
    return 0;
  }
  /* "." and ".." of the new directory, then the entry in the parent. */
  if (novusfs_dir_init(fs, &ndin, dir_ino, txid) != 0) {
    kputs("[NOVS] mkdir: dir_init failed\n");
    novusfs_wal_abort(fs, txid);
    novusfs_inode_free(fs, ino);
    return 0;
  }
  if (novusfs_dir_add(fs, &pdin, name, ino, txid) != 0) {
    kputs("[NOVS] mkdir: dir_add failed\n");
    novusfs_wal_abort(fs, txid);
    /* dir_init already took a data block for "." and ".." and the inode was
     * marked used on disk. Both are unreachable now: an aborted transaction
     * only discards the staged block images, not the bitmap bits. On a full
     * volume this used to burn one inode and one block per failed mkdir. */
    novusfs_free_inode_blocks(fs, &ndin);
    novusfs_inode_free(fs, ino);
    return 0;
  }
  pdin.nlinks++;

  /* The two inodes usually share an inode-table block, so they must be
   * persisted together - two separate records for one block would make
   * the second overwrite the first at replay time. */
  batch[0] = ndin;
  batch[1] = pdin;
  if (novusfs_inode_write_batch(fs, batch, 2, txid) != 0) {
    novusfs_wal_abort(fs, txid);
    return 0;
  }
  if (novusfs_wal_commit(fs, txid) != 0) {
    kputs("[NOVS] mkdir: novusfs_wal_commit failed\n");
    return 0;
  }
  return ino;
}

/* ------------------------------------------------------------------ */
/* Data IO                                                             */
/* ------------------------------------------------------------------ */

/* Map one block of `in`, and report whether the mapping had to be created.
 *
 * novusfs_inode_bmap(alloc=1) only hands out a block number; the data block
 * itself is not zeroed (unlike the indirect blocks, see inode.c). A partial
 * write that lands in a brand new block used to copy the request into
 * whatever the block held from its previous owner and then zero only the
 * bytes *after* the request. The bytes before the write offset are inside the
 * new file size and read back through the mapping instead of through the
 * sparse-hole path, so a file written at offset 10 with 4 bytes reported 10
 * bytes of somebody else's data as its own prefix. Asking the mapping first
 * with alloc=0 tells the caller which case it is, and it costs one lookup
 * because a hit returns before the allocator runs. */
static UINT64 map_block(novusfs_fs_t *fs, novusfs_inode_t *in, UINT64 lblk,
                        int *fresh) {
  UINT64 blk = novusfs_inode_bmap(fs, in, lblk, 0);

  if (blk != 0) {
    if (fresh != NULL) {
      *fresh = 0;
    }
    return blk;
  }
  blk = novusfs_inode_bmap(fs, in, lblk, 1);
  if (blk != 0 && fresh != NULL) {
    *fresh = 1;
  }
  return blk;
}

/* How many data blocks one transaction may carry.
 *
 * A transaction cannot reclaim the ring it is still writing into
 * (wal_make_room() refuses to move the tail past a record whose txid is the
 * active one), so the number of entries a single novusfs_wal_begin/commit pair
 * may hold is bounded by the ring: NOVUSFS_WAL_BLOCKS images of block_size
 * bytes. One 4 KiB data record costs novusfs_wal_entry_size(4096) bytes, so a
 * request larger than roughly 240 KiB used to reach "no room", abort, and
 * leave every block it had already allocated marked used in the bitmap with
 * no inode naming it - a write through vfs_write_file() of a 1 MiB update
 * package leaked ~64 blocks and then reported failure. The reserve covers
 * what a commit adds on top of the data records: the commit marker, the
 * dirty bitmap blocks and the inode-table block. */
#define WRITE_SEG_MAX_BLOCKS 48u

static UINT32 write_seg_blocks(const novusfs_fs_t *fs) {
  UINT64 per = novusfs_wal_entry_size(NOVUSFS_BLOCK_SIZE);
  UINT64 fit;

  if (fs == NULL || fs->wal_bytes == 0u || per == 0u) {
    return 1u;
  }
  fit = fs->wal_bytes / per;
  if (fit > WRITE_SEG_MAX_BLOCKS) {
    fit = WRITE_SEG_MAX_BLOCKS;
  }
  if (fit < 1u) {
    fit = 1u;
  }
  return (UINT32)fit;
}

/* Take back the mapping a failed request built for blocks that never
 * committed.
 *
 * The rollback below trims from the file's old end on, which covers every
 * block an extension added. It cannot cover a block the request mapped
 * *inside* the file - the first block of a hole it was filling - because that
 * logical block is below the old end. bmap() had already written the pointer
 * into the level block, straight to the medium, so the file would keep naming
 * a block whose record was thrown away: the hole reads the block's previous
 * contents (a deleted file's data) and the bitmap never hands the block out
 * again.
 *
 * `lblks` is the list of logical blocks the uncommitted part of the request
 * allocated a block for. It has to be that list and not a range: the pointer
 * is in the level block on the medium by the time this runs, so re-walking
 * the inode would show every one of them as "already part of the file".
 * Recording the allocation as it happens is the only place that still knows
 * the difference. */
static void undo_fresh_mapping(novusfs_fs_t *fs, novusfs_inode_t *in,
                               const UINT64 *lblks, UINT32 count) {
  UINT32 i;

  if (fs == NULL || in == NULL || lblks == NULL) {
    return;
  }
  for (i = 0; i < count; i++) {
    if (novusfs_inode_bmap(fs, in, lblks[i], 0) != 0u) {
      (VOID)novusfs_inode_unmap(fs, in, lblks[i]);
    }
  }
}

/* Give back what a failed request allocated beyond `committed` bytes.
 *
 * The data records of the open transaction are dropped by wal_abort() and the
 * inode that would have named the blocks was never persisted, so those blocks
 * are unreachable while the bitmap still says "used". novusfs_inode_trim()
 * walks the same mapping the request built and returns the data blocks plus
 * any indirect level the extension allocated; the trimmed inode is then
 * persisted in a transaction of its own so the release survives a power cut.
 *
 * `keep` is the file's end before the request, rounded up to a block: trim
 * only ever frees at or past it, so blocks that were already part of the file
 * are untouchable. An earlier version also required pos > old_size, on the
 * theory that a hole inside the file cannot be told from data that was always
 * there - but the range at or past the old end is extension by definition,
 * and the guard skipped exactly the most common failure: the first record of
 * an extension (pos == old_size, one block already mapped and already named
 * by the level block on the medium). That leaked one block per failed
 * attempt on an 8 MiB volume, which is what the bmap-alloc case measures. */
static void write_rollback(novusfs_fs_t *fs, novusfs_inode_t *in,
                           UINT64 committed, UINT64 old_size, UINT64 pos) {
  novusfs_inode_t fix;
  UINT64 keep;
  UINT64 txid;
  UINT32 freed;

  (void)pos;
  (void)old_size;
  if (fs == NULL || in == NULL) {
    return;
  }
  keep = (committed + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;
  fix = *in;
  freed = novusfs_inode_trim(fs, &fix, keep);
  fix.size = (UINT32)committed;
  txid = novusfs_wal_begin(fs);
  if (txid == 0) {
    kputs("[NOVS] write: rollback could not open a transaction\n");
    return;
  }
  if (novusfs_inode_write_tx(fs, &fix, txid) != 0 ||
      novusfs_wal_commit(fs, txid) != 0) {
    kputs("[NOVS] write: rollback inode not persisted\n");
    return;
  }
  if (freed != 0u) {
    kputs("[NOVS] write: rollback returned ");
    kputs_hex(freed);
    kputs(" blocks\n");
  }
}

/* Refuse a request that the volume cannot hold BEFORE a single block is
 * allocated.
 *
 * The alternative - discovering it halfway through - is what left blocks
 * behind: the allocator marks them used as the request walks the mapping, the
 * transaction that would have named them is aborted, and on a volume that is
 * already tight every retry ate another chunk of it. Walking the mapping with
 * alloc=0 costs one lookup per block of the request and changes nothing. */
/* Mapping blocks a request [first,last) has to allocate on top of its data
 * blocks: the single-indirect block, the double-indirect block, and the L1
 * blocks that are still empty inside an existing double-indirect block.
 *
 * This used to be a flat "+2 blocks of slack". On a volume that is nearly
 * full that slack is a lie: the last two free blocks were never usable (a
 * one-block append needs three), so `free=2` could never become `free=0` and
 * two separate host tests that fill a volume on purpose could not reach the
 * state they wanted to test. Charging exactly the levels the request really
 * allocates lets the volume fill to the last block, and still refuses the
 * request that would grow the mapping.
 *
 * A file that already has both levels pays nothing, which is the common case
 * for the append-heavy writes this is on the path of. */
static UINT64 write_new_levels(novusfs_fs_t *fs, novusfs_inode_t *in,
                               UINT64 first, UINT64 last) {
  UINT64 lv = 0;
  UINT64 dib_first = NOVUSFS_NDIR + NOVUSFS_INDIRECT_CNT;
  UINT64 g0, g1, g;

  if (last <= NOVUSFS_NDIR) {
    return 0; /* direct pointers only */
  }
  if (in->iblk == 0u) {
    lv++; /* the single-indirect block, the first time the file passes 7 */
  }
  if (last <= dib_first) {
    return lv;
  }
  if (in->diblk == 0u) {
    /* Nothing below the double-indirect pointer exists yet: the block itself
     * plus one L1 for every 512-block group the request lands in. */
    lv++;
    lv += (last - dib_first + NOVUSFS_INDIRECT_CNT - 1u) / NOVUSFS_INDIRECT_CNT;
    return lv;
  }
  /* The L1 pointers live in the double-indirect block. Read it and count the
   * empty ones the request lands in; a read failure charges every group it
   * touches, so the request is refused instead of failing halfway. */
  g0 = ((first > dib_first ? first : dib_first) - dib_first) /
       NOVUSFS_INDIRECT_CNT;
  g1 = ((last - 1u) - dib_first) / NOVUSFS_INDIRECT_CNT;
  if (novusfs_read_block(fs, in->diblk, fs->blkbuf) != 0) {
    return lv + (g1 - g0 + 1u);
  }
  for (g = g0; g <= g1 && g < NOVUSFS_INDIRECT_CNT; g++) {
    UINT64 v = 0;

    memcpy(&v, fs->blkbuf + g * sizeof(UINT64), sizeof(v));
    if (v == 0u) {
      lv++;
    }
  }
  return lv;
}

static int write_has_room(novusfs_fs_t *fs, novusfs_inode_t *in, UINT64 off,
                          UINT64 len) {
  UINT64 first = off / NOVUSFS_BLOCK_SIZE;
  UINT64 end = off + len;
  UINT64 last;
  UINT64 need = 0;
  UINT64 i;
  UINT64 free_blocks;

  if (end < off || end > NOVUSFS_FILE_MAX) return SVC_EFBIG;
  last = (end + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;
  for (i = first; i < last; i++) {
    if (novusfs_inode_bmap(fs, in, i, 0) == 0u) {
      need++;
    }
  }
  if (need == 0u) {
    return 0;
  }
  /* Plus the mapping blocks this request grows, and only those: a blanket
   * reserve kept the last blocks of a full volume unusable (see above). */
  need += write_new_levels(fs, in, first, last);
  if (novusfs_balloc_free_count_checked(fs, &free_blocks) != 0) return SVC_EIO;
  if (need > free_blocks) {
    kputs("[NOVS] write: ");
    kputs_hex(need);
    kputs(" blocks needed, ");
    kputs_hex(free_blocks);
    kputs(" free\n");
    return SVC_ENOSPC;
  }
  return 0;
}

static INT64 write_data(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                        const void *data, UINT64 len, int replace_tail) {
  novusfs_inode_t in;
  const UINT8 *src = (const UINT8 *)data;
  UINT64 old_size;
  UINT64 committed;   /* bytes of this request already durable */
  UINT64 pos = off;
  UINT64 done = 0;
  /* Logical blocks the uncommitted part of this request allocated a block for;
   * they are what a failure has to take back. Cleared at every segment commit,
   * so a block an earlier segment made durable is never in here. */
  UINT64 fresh_lblks[WRITE_SEG_MAX_BLOCKS];
  UINT32 fresh_n = 0;
  UINT64 txid;
  UINT32 seg_blocks;
  UINT32 seg_used = 0;

  if (fs == NULL || !fs->mounted || data == NULL) {

    return -1;
  }
  if (len == 0 && !replace_tail) {
    return 0;
  }
  if (novusfs_inode_read(fs, ino, &in) != 0) {

    return -1;
  }
  if (in.mode != NOVUSFS_IFILE && in.mode != NOVUSFS_ILNK) {

    return -1;
  }
  int room = write_has_room(fs, &in, off, len);
  if (room != 0) return room;
  txid = novusfs_wal_begin(fs);
  if (txid == 0) {
    kputs("[NOVS] write: novusfs_wal_begin refused\n");
    return -1;
  }
  old_size = in.size;
  committed = old_size;   /* nothing of this request is on disk yet */
  seg_blocks = write_seg_blocks(fs);

  /* Split the request at block boundaries: each iteration logs a complete
   * post-write block image, including untouched bytes from partial writes.
   * Partial blocks are read first so bytes outside the span are preserved. */
  while (done < len) {
    UINT64 lblk = pos / NOVUSFS_BLOCK_SIZE;
    UINT64 boff = pos % NOVUSFS_BLOCK_SIZE;
    UINT64 chunk = NOVUSFS_BLOCK_SIZE - boff;
    UINT64 blk;
    int    fresh = 0;

    if (chunk > len - done) {
      chunk = len - done;
    }
    blk = map_block(fs, &in, lblk, &fresh);
    if (blk == 0) {
      kputs("[NOVS] write: bmap out of blocks\n");
      goto fail;
    }
    if (fresh != 0 && fresh_n < WRITE_SEG_MAX_BLOCKS) {
      /* Remember what this request allocated: bmap already put the pointer in
       * the level block on the medium, so nothing else can tell it apart from
       * a block the file always had. */
      fresh_lblks[fresh_n++] = lblk;
    }
    if (chunk == NOVUSFS_BLOCK_SIZE) {
      /* Whole block: no need to preserve previous contents. */
      memcpy(fs->blkbuf, src + done, chunk);
    } else if (fresh != 0) {
      /* Nothing in this block is part of the file yet: every byte outside the
       * request - before it as well as after it - is a hole and has to read
       * as zero. Reading the block would publish its previous contents. */
      memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
      memcpy(fs->blkbuf + boff, src + done, chunk);
    } else {
      UINT64 end;
      UINT64 tail;

      if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
        goto fail;
      }
      memcpy(fs->blkbuf + boff, src + done, chunk);

      /* Anything past EOF must read back as zero, otherwise a freshly
       * allocated block would expose whatever the ramdisk held. */
      end = boff + chunk;
      if (pos + chunk > old_size && end < NOVUSFS_BLOCK_SIZE) {
        tail = NOVUSFS_BLOCK_SIZE - end;
        memset(fs->blkbuf + end, 0, tail);
      }
    }
    /* Redo record first: the block itself is only written at commit. */
    if (novusfs_wal_log_block(fs, txid, blk, fs->blkbuf, NOVUSFS_BLOCK_SIZE) != 0) {
      kputs("[NOVS] write: novusfs_wal_log_block failed\n");
      goto fail;
    }
    pos += chunk;
    done += chunk;
    seg_used++;
    if (seg_used >= seg_blocks && done < len) {
      /* The ring cannot reclaim records of the transaction that is writing
       * them, so close this one before it fills up and continue in a fresh
       * transaction. The inode goes out with every segment: a power cut
       * between two of them leaves a file whose size matches the bytes that
       * are actually replayed. */
      novusfs_inode_t mid = in;

      if ((UINT64)mid.size < pos) {
        mid.size = (UINT32)pos;
      }
      mid.mtime = ++fs->mtime_counter;
      if (novusfs_inode_write_tx(fs, &mid, txid) != 0 ||
          novusfs_wal_commit(fs, txid) != 0) {
        kputs("[NOVS] write: segment commit failed\n");
        novusfs_wal_abort(fs, txid);
        undo_fresh_mapping(fs, &in, fresh_lblks, fresh_n);
        write_rollback(fs, &in, committed, old_size, pos);
        return -1;
      }
      committed = pos;
      fresh_n = 0; /* everything up to here is durable and named by the inode */
      seg_used = 0;
      txid = novusfs_wal_begin(fs);
      if (txid == 0) {
        /* The earlier segments are durable and named by the inode; there is
         * nothing left to undo. */
        kputs("[NOVS] write: segment begin refused\n");
        return -1;
      }
    }
  }

  if (replace_tail || pos > in.size) {
    if (pos < in.size) {
      /* A shorter rewrite ends the file earlier: the blocks past the new end
       * are about to become unreachable while the bitmap still says they are
       * taken, so hand them back before the inode records the shorter size.
       * A staging bank that shrinks on every update would otherwise eat the
       * volume a block at a time with nothing left to name them. */
      (void)novusfs_inode_trim(fs, &in,
                               (pos + NOVUSFS_BLOCK_SIZE - 1u) /
                                   NOVUSFS_BLOCK_SIZE);
    }
    in.size = (UINT32)pos;
  }
  in.mtime = ++fs->mtime_counter;
  if (novusfs_inode_write_tx(fs, &in, txid) != 0) {
    kputs("[NOVS] write: inode_write_tx failed\n");
    novusfs_wal_abort(fs, txid);
    undo_fresh_mapping(fs, &in, fresh_lblks, fresh_n);
    write_rollback(fs, &in, committed, old_size, pos);
    return -1;
  }
  if (novusfs_wal_commit(fs, txid) != 0) {
    kputs("[NOVS] write: novusfs_wal_commit failed\n");
    undo_fresh_mapping(fs, &in, fresh_lblks, fresh_n);
    write_rollback(fs, &in, committed, old_size, pos);
    return -1;
  }
  return (INT64)done;

fail:
  novusfs_wal_abort(fs, txid);
  undo_fresh_mapping(fs, &in, fresh_lblks, fresh_n);
  write_rollback(fs, &in, committed, old_size, pos);
  return -1;
}

INT64 novusfs_write(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                    const void *data, UINT64 len) {
  return write_data(fs, ino, off, data, len, 0);
}

INT64 novusfs_replace_tail(novusfs_fs_t *fs, UINT32 ino, UINT32 off,
                           const void *data, UINT32 len) {
  if (len > 0xffffffffu - off) return -1;
  return write_data(fs, ino, off, data, len, 1);
}

int novusfs_write_direct(novusfs_fs_t *fs, UINT32 ino, UINT64 off,
                         const void *data, UINT64 len) {
  novusfs_inode_t in;
  const UINT8 *src = (const UINT8 *)data;
  UINT64 pos = off;
  UINT64 done = 0;

  if (fs == NULL || !fs->mounted || data == NULL) {

    return -1;
  }
  if (len == 0) {
    return 0;
  }
  if (novusfs_inode_read(fs, ino, &in) != 0) {

    return -1;
  }
  if (in.mode != NOVUSFS_IFILE) {

    return -1;
  }
  int room = write_has_room(fs, &in, off, len);
  if (room != 0) return room;
  /* Straight-through (txid == 0): no WAL, so the 256 KiB ring cannot thrash
   * a multi-megabyte asset. Each block is written directly; the bitmap and
   * inode are written through too, and the caller rebuilds the Merkle tree.
   *
   * Those blocks are about to change without a record of their own, so the
   * ring has to stop protecting them first: commit already redid every
   * record it holds, but the bytes stay live until the next checkpoint, and
   * a power loss in between would let the next mount replay them over the
   * data written below. Retire (and flush) before the first block moves. */
  if (novusfs_wal_retire(fs) != 0) {
    return -1;
  }
  while (done < len) {
    UINT64 lblk = pos / NOVUSFS_BLOCK_SIZE;
    UINT64 boff = pos % NOVUSFS_BLOCK_SIZE;
    UINT64 chunk = NOVUSFS_BLOCK_SIZE - boff;
    UINT64 blk;
    int    fresh = 0;

    if (chunk > len - done) {
      chunk = len - done;
    }
    blk = map_block(fs, &in, lblk, &fresh);
    if (blk == 0) {

      return -1;
    }
    if (chunk == NOVUSFS_BLOCK_SIZE) {
      memcpy(fs->blkbuf, src + done, chunk);
    } else if (fresh != 0) {
      /* Same reason as write_data(): a block that was only just allocated
       * holds its predecessor's bytes, and the ones in front of the request
       * are part of the file now. */
      memset(fs->blkbuf, 0, NOVUSFS_BLOCK_SIZE);
      memcpy(fs->blkbuf + boff, src + done, chunk);
    } else {
      UINT64 end = boff + chunk;
      if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
        return -1;
      }
      memcpy(fs->blkbuf + boff, src + done, chunk);
      if (pos + chunk > in.size && end < NOVUSFS_BLOCK_SIZE) {
        memset(fs->blkbuf + end, 0, NOVUSFS_BLOCK_SIZE - end);
      }
    }
    if (novusfs_write_block(fs, blk, fs->blkbuf) != 0) {
      return -1;
    }
    pos += chunk;
    done += chunk;
  }
  if (pos > in.size) {
    in.size = (UINT32)pos;
  }
  in.mtime = ++fs->mtime_counter;
  if (novusfs_inode_write(fs, &in) != 0) {

    return -1;
  }
  return (int)done;
}

INT64 novusfs_read(novusfs_fs_t *fs, UINT32 ino, UINT64 off, void *dst,
                   UINT64 len) {
  novusfs_inode_t in;
  UINT8 *out = (UINT8 *)dst;
  UINT64 pos = off;
  UINT64 done = 0;

  if (fs == NULL || !fs->mounted || dst == NULL) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }
  if (novusfs_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (in.mode != NOVUSFS_IFILE && in.mode != NOVUSFS_ILNK) {
    return -1;
  }
  if (off >= (UINT64)in.size) {
    return 0;
  }
  if (off + len > (UINT64)in.size) {
    len = (UINT64)in.size - off;
  }
  while (done < len) {
    UINT64 lblk = pos / NOVUSFS_BLOCK_SIZE;
    UINT64 boff = pos % NOVUSFS_BLOCK_SIZE;
    UINT64 chunk = NOVUSFS_BLOCK_SIZE - boff;
    UINT64 blk;

    if (chunk > len - done) {
      chunk = len - done;
    }
    blk = novusfs_inode_bmap(fs, &in, lblk, 0);
    if (blk == 0) {
      /* Sparse hole: reads as zeros. */
      memset(out + done, 0, chunk);
    } else {
      if (novusfs_read_block(fs, blk, fs->blkbuf) != 0) {
        return -1;
      }
      memcpy(out + done, fs->blkbuf + boff, chunk);
    }
    pos += chunk;
    done += chunk;
  }
  return (INT64)done;
}

int novusfs_stat(novusfs_fs_t *fs, UINT32 ino, UINT64 *out_size,
                 UINT16 *out_mode) {
  novusfs_inode_t in;

  if (fs == NULL || !fs->mounted) {
    return -1;
  }
  if (novusfs_inode_read(fs, ino, &in) != 0) {
    return -1;
  }
  if (out_size != NULL) {
    *out_size = in.size;
  }
  if (out_mode != NULL) {
    *out_mode = in.mode;
  }
  return 0;
}

/* Unlike the ordinary bmap lookup, a failed pointer-block read must not
 * masquerade as a hole when changing which bytes an inode exposes. */
static int resize_read_block(novusfs_fs_t *fs, UINT64 blk, void *buf) {
  if (blk < fs->data_start || blk - fs->data_start >= fs->data_blocks ||
      novusfs_read_block(fs, blk, buf) != 0) {
    return SVC_EIO;
  }
  return 0;
}

static int resize_zero_tail(novusfs_fs_t *fs, const novusfs_inode_t *in,
                            UINT64 eof, UINT64 txid) {
  UINT64 boff = eof % NOVUSFS_BLOCK_SIZE;
  UINT64 lblk = eof / NOVUSFS_BLOCK_SIZE;
  UINT64 blk;
  UINT64 *entries = (UINT64 *)(VOID *)fs->blkbuf;

  if (boff == 0u) {
    return 0;
  }
  if (lblk < NOVUSFS_NDIR) {
    blk = in->dblock[lblk];
  } else {
    lblk -= NOVUSFS_NDIR;
    if (lblk < NOVUSFS_INDIRECT_CNT) {
      blk = in->iblk;
    } else {
      lblk -= NOVUSFS_INDIRECT_CNT;
      blk = in->diblk;
      if (blk != 0u) {
        if (resize_read_block(fs, blk, entries) != 0) {
          return SVC_EIO;
        }
        blk = entries[lblk / NOVUSFS_INDIRECT_CNT];
      }
      lblk %= NOVUSFS_INDIRECT_CNT;
    }
    if (blk != 0u) {
      if (resize_read_block(fs, blk, entries) != 0) {
        return SVC_EIO;
      }
      blk = entries[lblk];
    }
  }
  if (blk == 0u) {
    return 0;
  }
  if (resize_read_block(fs, blk, fs->blkbuf) != 0) {
    return SVC_EIO;
  }
  memset(fs->blkbuf + boff, 0, NOVUSFS_BLOCK_SIZE - boff);
  return novusfs_wal_log_block(fs, txid, blk, fs->blkbuf,
                              NOVUSFS_BLOCK_SIZE) == 0 ? 0 : SVC_EIO;
}

typedef struct resize_map_edit {
  UINT64 block;
  UINT64 *image;
} resize_map_edit_t;

/* Rewrite at most one partially kept leaf. Entirely discarded pointer
 * blocks only need bitmap edits, no redo for the old contents. */
static int resize_trim_leaf(novusfs_fs_t *fs, UINT64 blk, UINT64 keep,
                            novusfs_bmap_edit_t **edits, UINT32 *freed,
                            UINT64 *remaining, UINT64 txid) {
  UINT64 *entries = (UINT64 *)(VOID *)fs->blkbuf;
  int changed = 0, live = 0, rc;

  *remaining = blk;
  if (blk == 0u || keep >= NOVUSFS_INDIRECT_CNT) {
    return 0;
  }
  if (resize_read_block(fs, blk, entries) != 0) {
    return SVC_EIO;
  }
  for (UINT64 i = 0; i < NOVUSFS_INDIRECT_CNT; i++) {
    if (entries[i] == 0u) {
      continue;
    }
    if (i < keep) {
      live = 1;
      continue;
    }
    rc = novusfs_bmap_stage_free(fs, edits, entries[i]);
    if (rc != 0) {
      return rc;
    }
    entries[i] = 0;
    ++*freed;
    changed = 1;
  }
  if (!live) {
    rc = novusfs_bmap_stage_free(fs, edits, blk);
    if (rc != 0) {
      return rc;
    }
    ++*freed;
    *remaining = 0;
  } else if (changed && novusfs_wal_log_block(fs, txid, blk, entries,
                                              NOVUSFS_BLOCK_SIZE) != 0) {
    return SVC_EIO;
  }
  return 0;
}

static int resize_trim(novusfs_fs_t *fs, novusfs_inode_t *in, UINT64 keep,
                       novusfs_bmap_edit_t **edits, UINT64 txid) {
  const UINT64 dbl_base = NOVUSFS_NDIR + NOVUSFS_INDIRECT_CNT;
  UINT32 freed = 0;
  UINT64 left;
  int rc;

  for (UINT64 i = keep; i < NOVUSFS_NDIR; i++) {
    if (in->dblock[i] != 0u) {
      rc = novusfs_bmap_stage_free(fs, edits, in->dblock[i]);
      if (rc != 0) {
        return rc;
      }
      in->dblock[i] = 0;
      freed++;
    }
  }
  rc = resize_trim_leaf(fs, in->iblk, keep > NOVUSFS_NDIR ? keep - NOVUSFS_NDIR : 0u,
                        edits, &freed, &left, txid);
  if (rc != 0) {
    return rc;
  }
  in->iblk = left;
  if (in->diblk != 0u) {
    UINT64 *root = novusfs_alloc(NOVUSFS_BLOCK_SIZE);
    int changed = 0, live = 0;

    if (root == NULL) {
      return SVC_ENOMEM;
    }
    rc = resize_read_block(fs, in->diblk, root);
    for (UINT64 i = 0; rc == 0 && i < NOVUSFS_INDIRECT_CNT; i++) {
      UINT64 start = dbl_base + i * NOVUSFS_INDIRECT_CNT;

      rc = resize_trim_leaf(fs, root[i], keep > start ? keep - start : 0u,
                            edits, &freed, &left, txid);
      live |= left != 0u;
      changed |= left != root[i];
      root[i] = left;
    }
    if (rc == 0 && !live) {
      rc = novusfs_bmap_stage_free(fs, edits, in->diblk);
      if (rc == 0) {
        in->diblk = 0;
        freed++;
      }
    } else if (rc == 0 && changed &&
               novusfs_wal_log_block(fs, txid, in->diblk, root,
                                     NOVUSFS_BLOCK_SIZE) != 0) {
      rc = SVC_EIO;
    }
    novusfs_free(root);
    if (rc != 0) {
      return rc;
    }
  }
  if (freed > in->blocks) {
    return SVC_EIO;
  }
  in->blocks -= freed;
  return 0;
}

int novusfs_resize(novusfs_fs_t *fs, UINT32 ino, UINT64 size) {
  novusfs_inode_t in;
  novusfs_bmap_edit_t *edits = NULL;
  UINT64 old_size, txid;
  int home_durable, rc;

  if (fs == NULL || !fs->mounted) {
    return SVC_EINVAL;
  }
  if (size > NOVUSFS_FILE_MAX || size > (UINT64)(UINT32)~0u) {
    return SVC_EFBIG;
  }
  if (ino == 0u || ino >= fs->sb.inode_count) {
    return SVC_ENOENT;
  }
  if (fs->wal_active_txid != 0u) {
    return SVC_EBUSY;
  }
  /* Do not take a snapshot of home metadata over unresolved older redo. */
  if (fs->wal_corrupt || fs->wal_redo_pending ||
      novusfs_inode_read(fs, ino, &in) != 0) {
    return SVC_EIO;
  }
  if (in.mode != NOVUSFS_IFILE) {
    return in.mode == NOVUSFS_IDIR ? SVC_EISDIR : SVC_ENOENT;
  }
  old_size = in.size;
  if (old_size > NOVUSFS_FILE_MAX) {
    return SVC_EIO;
  }
  if (size == old_size && (size != 0u || in.blocks == 0u)) {
    return 0;
  }
  if (novusfs_bmap_sync(fs) != 0 || novusfs_wal_retire(fs) != 0) {
    return SVC_EIO;
  }
  txid = novusfs_wal_begin(fs);
  if (txid == 0u) {
    return SVC_EIO;
  }

  /* Redo installs the new EOF before the tail is cleared, so even interrupted
   * shrinking redo will not expose the zeros as part of the old file. On
   * extension clear the old EOF tail first, before making it visible. */
  if (size > old_size) {
    rc = resize_zero_tail(fs, &in, old_size, txid);
  } else {
    rc = resize_trim(fs, &in, (size + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE,
                     &edits, txid);
  }
  in.size = (UINT32)size;
  in.mtime = ++fs->mtime_counter;
  if (rc == 0 && novusfs_inode_write_tx(fs, &in, txid) != 0) {
    rc = SVC_EIO;
  }
  if (rc == 0 && size < old_size) {
    rc = resize_zero_tail(fs, &in, size, txid);
  }
  if (rc == 0) {
    rc = novusfs_bmap_log_edits(fs, edits, txid);
  }
  if (edits != NULL) {
    novusfs_bmap_invalidate(fs);
  }
  novusfs_bmap_drop_edits(edits);
  if (rc != 0) {
    novusfs_wal_abort(fs, txid);
    return rc;
  }
  rc = novusfs_wal_commit_applied(fs, txid, &home_durable);
  return rc == 0 || home_durable ? 0 : SVC_EIO;
}

int novusfs_truncate(novusfs_fs_t *fs, UINT32 ino) {
  return novusfs_resize(fs, ino, 0u) == 0 ? 0 : -1;
}

UINT32 novusfs_lookup_path(novusfs_fs_t *fs, UINT32 dir_ino,
                           const char *path) {
  UINT32 cur = dir_ino;
  const char *p = path;

  if (fs == NULL || !fs->mounted || p == NULL) {
    return 0;
  }
  if (*p == '/') {
    cur = fs->sb.root_inode;
    p++;
  }
  while (*p != '\0') {
    char comp[NOVUSFS_NAME_MAX + 1u];
    UINTN n = 0;
    int over = 0;

    while (*p != '\0' && *p != '/') {
      if (n < NOVUSFS_NAME_MAX) {
        comp[n++] = *p;
      } else {
        over = 1;
      }
      p++;
    }
    comp[n] = '\0';
    if (*p == '/') {
      p++;
    }
    if (n == 0) {
      continue;
    }
    /* A component longer than the volume stores cannot exist here, so the
     * walk has to fail instead of resolving its 56-byte prefix: the truncation
     * made "/<57 chars>" answer the inode of "/<56 chars>" - a silently
     * different file than the one that was asked for. */
    if (over != 0) {
      return 0;
    }
    /* "." and ".." are real entries, so plain lookup handles them. */
    cur = novusfs_dir_lookup(fs, cur, comp);
    if (cur == 0) {
      return 0;
    }
  }
  return cur;
}

/* ------------------------------------------------------------------ */
/* Self test                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
  UINTN   count;
  UINT32  found;
  const char *want;
} ls_ctx_t;

static void ls_cb(void *ctx, UINT32 ino, const char *name) {
  ls_ctx_t *c = (ls_ctx_t *)ctx;

  c->count++;
  if (c->want != NULL && streq(name, c->want)) {
    c->found = ino;
  }
}

/* Report one check. `ok` non-zero means PASS. */
static int check(const char *what, int ok) {
  kputs("[NOVS] ");
  kputs(ok ? "PASS " : "FAIL ");
  kputs(what);
  kputs("\n");
  return ok ? 0 : -1;
}

int novusfs_selftest(void) {
  blkdev_t *dev;
  novusfs_fs_t *fs = &g_novusfs;
  int fails = 0;
  UINT32 root;
  UINT32 sysdir;
  UINT32 file;
  UINT32 tmp;
  ls_ctx_t ls;
  UINT64 size = 0;
  UINT16 mode = 0;
  UINT64 used;
  UINT64 valid;
  INT64 n;
  char buf[64];
  const char *msg = "Hello NovusFS!";
  UINT64 msg_len = 14u; /* strlen("Hello NovusFS!") */

  kputs("[NOVS] === M3 selftest: NovusFS + WAL + Merkle ===\n");

  /* 1. Backing device. */
  dev = blkdev_ramdisk_init(NOVUSFS_TEST_DISK_BYTES);
  if (dev == NULL) {
    kputs("[NOVS] FAIL blkdev_ramdisk_init (no PMM pages?)\n");
    return -1;
  }
  kputs("[NOVS] ramdisk: ");
  nvfs_put_dec(dev->sector_count);
  kputs(" sectors\n");

  /* 2. Format. */
  if (novusfs_format(fs, dev) != 0) {
    kputs("[NOVS] FAIL format\n");
    return -1;
  }
  novusfs_dump_layout(fs);
  root = fs->sb.root_inode;
  fails += check("format + root inode", root != 0);

  /* 3. Root directory contains ".", ".." and the seeded top-level tree. */
  ls.count = 0;
  ls.found = 0;
  ls.want = ".";
  if (novusfs_dir_readdir(fs, root, ls_cb, &ls) != 0) {
    fails += check("readdir root", 0);
  } else {
    fails += check("readdir root: . .. + seeded top dirs + self ref",
                   ls.count == 2u + novusfs_root_top_count() &&
                   ls.found == root);
  }

  /* 4. mkdir. */
  sysdir = novusfs_mkdir(fs, root, "system");
  fails += check("mkdir /system", sysdir != 0);
  tmp = novusfs_dir_lookup(fs, root, "system");
  fails += check("lookup /system matches mkdir", tmp != 0 && tmp == sysdir);
  tmp = novusfs_lookup_path(fs, root, "/system");
  fails += check("path lookup /system", tmp == sysdir);

  /* 5. creat + write + read. */
  file = novusfs_creat(fs, sysdir, "hello.txt");
  fails += check("creat /system/hello.txt", file != 0);

  n = novusfs_write(fs, file, 0, msg, msg_len);
  fails += check("write returns full length", n == (INT64)msg_len);

  memset(buf, 0, sizeof(buf));
  n = novusfs_read(fs, file, 0, buf, sizeof(buf));
  fails += check("read returns full length", n == (INT64)msg_len);
  fails += check("read back matches write", streq(buf, msg));

  /* 6. stat. */
  if (novusfs_stat(fs, file, &size, &mode) != 0) {
    fails += check("stat", 0);
  } else {
    fails += check("stat size and mode",
                   size == msg_len && mode == NOVUSFS_IFILE);
  }

  /* 7. Directory listing shows the new file. */
  ls.count = 0;
  ls.found = 0;
  ls.want = "hello.txt";
  if (novusfs_dir_readdir(fs, sysdir, ls_cb, &ls) != 0) {
    fails += check("readdir /system", 0);
  } else {
    /* "." and ".." from mkdir, plus the file created below. */
    fails += check("readdir /system finds hello.txt",
                   ls.found == file && ls.count == 3u);
  }

  /* 8. WAL state. A commit checkpoints the ring - the tail is moved up to the
   * write pointer in the same superblock flush that publishes the redo - so
   * after the committed writes above there is nothing left to replay, and a
   * later straight-through write cannot be rolled back by a stale record.
   * The record format still has to verify while a transaction is open. */
  used = novusfs_wal_used_bytes(fs);
  fails += check("wal empty after commit", used == 0u);
  fails += check("wal not marked corrupt", !fs->wal_corrupt);

  {
    UINT64 txid = novusfs_wal_begin(fs);
    fails += check("wal begin", txid != 0u);
    /* buf is 64 bytes: log a partial record, never a whole block. */
    memset(buf, 0, sizeof(buf));
    fails += check("wal log block",
                   txid != 0u &&
                       novusfs_wal_log_block(fs, txid, fs->data_start, buf,
                                     sizeof(buf)) == 0);
    used = novusfs_wal_used_bytes(fs);
    valid = novusfs_wal_verify(fs);
    fails += check("wal used > 0 while open", used > 0u);
    fails += check("wal entries verify (CRC-32)",
                   valid > 0u && !fs->wal_corrupt);
    if (txid != 0u) {
      novusfs_wal_abort(fs, txid);
    }
    fails += check("wal empty after abort", novusfs_wal_used_bytes(fs) == 0u);
  }
  kputs("[NOVS] wal: used=");
  nvfs_put_dec(used);
  kputs(" bytes, entries=");
  nvfs_put_dec(valid);
  kputs("\n");

  /* 9. Remount: everything must survive, and recovery replays cleanly. */
  novusfs_unmount(fs);
  if (novusfs_mount(fs, dev) != 0) {
    fails += check("remount", 0);
    return (fails == 0) ? 0 : -1;
  }
  fails += check("remount", 1);

  tmp = novusfs_lookup_path(fs, fs->sb.root_inode, "/system/hello.txt");
  fails += check("remount: file still reachable", tmp == file);

  memset(buf, 0, sizeof(buf));
  n = novusfs_read(fs, tmp, 0, buf, sizeof(buf));
  fails += check("remount: contents intact",
                 n == (INT64)msg_len && streq(buf, msg));

  /* 10. Larger write spanning several blocks, read back and verified. */
  {
    UINT64 big_len = NOVUSFS_BLOCK_SIZE * 2u + 100u;
    static UINT8 wbuf[NOVUSFS_BLOCK_SIZE * 3u];
    static UINT8 rbuf[NOVUSFS_BLOCK_SIZE * 3u];
    UINT64 i;
    int same;

    for (i = 0; i < big_len; i++) {
      wbuf[i] = (UINT8)(i * 7u + 3u);
    }
    n = novusfs_write(fs, file, 0, wbuf, big_len);
    fails += check("multi-block write", n == (INT64)big_len);

    memset(rbuf, 0, sizeof(rbuf));
    n = novusfs_read(fs, file, 0, rbuf, big_len);
    same = (n == (INT64)big_len);
    if (same) {
      for (i = 0; i < big_len; i++) {
        if (rbuf[i] != wbuf[i]) {
          same = 0;
          break;
        }
      }
    }
    fails += check("multi-block read matches", same);
  }

  /* 11. Rename over an existing file - the "write a temp, rename it over the
   * real file" commit every updater uses. The replaced file loses its last
   * name, so its data blocks and inode have to come back to the bitmaps in
   * the same operation; leaving them marked in use is a permanent leak. */
  {
    UINT32 victim;
    UINT32 repl;
    UINT64 free_before;
    UINT64 free_after;
    novusfs_inode_t dead;
    static UINT8 small[64];
    for (UINT32 k = 0; k < sizeof(small); k++) {
      small[k] = (UINT8)(0xA5u ^ k);
    }
    victim = novusfs_creat(fs, sysdir, "replace.me");
    repl = novusfs_creat(fs, sysdir, "replacement");
    if (victim == 0u || repl == 0u) {
      fails += check("rename over existing: setup", 0);
    } else if (novusfs_write(fs, victim, 0, small, sizeof(small)) !=
               (INT64)sizeof(small)) {
      fails += check("rename over existing: seed write", 0);
    } else {
      free_before = novusfs_balloc_free_count(fs);
      fails += check("rename over existing",
                     novusfs_rename(fs, sysdir, "replacement", sysdir,
                                    "replace.me") == 0);
      free_after = novusfs_balloc_free_count(fs);
      fails += check("rename: name resolves to the new file",
                     novusfs_dir_lookup(fs, sysdir, "replace.me") == repl &&
                         novusfs_dir_lookup(fs, sysdir, "replacement") == 0u);
      fails += check("rename: replaced file's block came back",
                     free_after == free_before + 1u);
      fails += check("rename: replaced inode released",
                     novusfs_inode_read(fs, victim, &dead) == 0 &&
                         dead.mode == NOVUSFS_IFREE);
      fails += check("rename: same name is a no-op",
                     novusfs_rename(fs, sysdir, "replace.me", sysdir,
                                    "replace.me") == 0 &&
                         novusfs_dir_lookup(fs, sysdir, "replace.me") == repl);
      (void)novusfs_unlink(fs, sysdir, "replace.me");
    }
  }

  /* 11b. Renaming a directory has to keep the tree a tree: it may not move
   * into its own subtree, and after a move its ".." and both parents' link
   * counts have to describe the new place. */
  {
    UINT32 a = novusfs_mkdir(fs, root, "ren_a");
    UINT32 inner = 0;
    UINT32 b = 0;
    UINT32 moved = 0;
    novusfs_inode_t r_before;
    novusfs_inode_t r_after;
    novusfs_inode_t mv;

    fails += check("dir rename: mkdir a", a != 0);
    if (a != 0u) {
      inner = novusfs_mkdir(fs, a, "inner");
    }
    fails += check("dir rename: mkdir a/inner", inner != 0);
    fails += check("dir rename: into own subtree refused",
                   a != 0u && inner != 0u &&
                       novusfs_rename(fs, root, "ren_a", inner, "loop") != 0);
    fails += check("dir rename: tree unchanged after refusal",
                   a != 0u && inner != 0u &&
                       novusfs_dir_lookup(fs, root, "ren_a") == a &&
                       novusfs_dir_lookup(fs, inner, "loop") == 0u);
    b = novusfs_mkdir(fs, root, "ren_b");
    fails += check("dir rename: mkdir b", b != 0);
    fails += check("dir rename: root readable",
                   novusfs_inode_read(fs, root, &r_before) == 0);
    fails += check("dir rename: move a under b",
                   b != 0u && novusfs_rename(fs, root, "ren_a", b, "moved") == 0);
    moved = b != 0u ? novusfs_dir_lookup(fs, b, "moved") : 0u;
    fails += check("dir rename: entry follows the move", moved == a && a != 0u);
    fails += check("dir rename: subtree still reachable",
                   moved != 0u && inner != 0u &&
                       novusfs_dir_lookup(fs, moved, "inner") == inner);
    fails += check("dir rename: \"..\" follows the new parent",
                   moved != 0u && novusfs_dir_lookup(fs, moved, "..") == b);
    fails += check("dir rename: old parent gave one link back",
                   novusfs_inode_read(fs, root, &r_after) == 0 &&
                       r_after.nlinks + 1u == r_before.nlinks);
    fails += check("dir rename: moved dir keeps its own link count",
                   moved != 0u && novusfs_inode_read(fs, moved, &mv) == 0 &&
                       mv.nlinks == 3u);
    /* The tree stays in place: the checks below only look at Merkle state and
     * a ramdisk is formatted fresh on every boot, so there is nothing to undo.
     */
  }

  /* 12. Merkle tree over the protected region (README 4.2.2). */
  fails += check("merkle build", novusfs_merkle_build(fs, NULL) == 0);
  fails += check("merkle verify after build",
                 novusfs_merkle_verify(fs, NULL) == NOVUSFS_MERKLE_OK);
  kputs("[NOVS] merkle: leaves=");
  nvfs_put_dec(fs->sb.merkle_leaf_count);
  kputs(" height=");
  nvfs_put_dec(fs->sb.merkle_height);
  kputs("\n");

  /* 13. A committed transaction must drop the stored root's validity:
   * the tree no longer describes the image. */
  n = novusfs_write(fs, file, 0, msg, msg_len);
  fails += check("merkle invalidated by a committed write",
                 n == (INT64)msg_len && fs->sb.merkle_valid == 0u);
  fails += check("merkle reports not-built while invalid",
                 novusfs_merkle_verify(fs, NULL) ==
                     NOVUSFS_MERKLE_NOT_BUILT);
  fails += check("merkle rebuild after write",
                 novusfs_merkle_build(fs, NULL) == 0 &&
                 novusfs_merkle_verify(fs, NULL) == NOVUSFS_MERKLE_OK);

  /* 14. Flip one byte straight on the device, bypassing the filesystem:
   * the tree must detect it (README 18). */
  {
    /* static: a 512-byte frame in the middle of an already deep call
     * chain is not worth spending kernel stack on. */
    static UINT8 sector[BLKDEV_SECTOR_SIZE];
    UINT64 sec = fs->data_start * (UINT64)NOVUSFS_SECTORS_PER_BLOCK;

    if (blkdev_read(dev, sec, 1, sector) != 0) {
      fails += check("merkle tamper setup", 0);
    } else {
      sector[0] ^= 0xffu;
      fails += check("merkle tamper setup",
                     blkdev_write(dev, sec, 1, sector) == 0);
      fails += check("merkle detects tampering",
                     novusfs_merkle_verify(fs, NULL) ==
                         NOVUSFS_MERKLE_MISMATCH);

      /* Undo the damage and rebuild: the image is sound again. */
      sector[0] ^= 0xffu;
      (VOID)blkdev_write(dev, sec, 1, sector);
      fails += check("merkle rebuild after restore",
                     novusfs_merkle_build(fs, NULL) == 0 &&
                     novusfs_merkle_verify(fs, NULL) == NOVUSFS_MERKLE_OK);
    }
  }

  kputs("[NOVS] === selftest ");
  kputs(fails == 0 ? "PASSED" : "FAILED");
  kputs(" ===\n");

  novusfs_unmount(fs);
  return (fails == 0) ? 0 : -1;
}
