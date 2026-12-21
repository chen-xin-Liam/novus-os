/**
 * Novus OS - read-only FAT12/16/32 volume reader.
 *
 * Transfers are in 512-byte sectors through blkdev_read(); a bounce buffer
 * makes every access a whole hardware block, which is what 4Kn devices
 * need. No allocation: the node table is fixed and a directory is scanned
 * at most once. A directory holding more names than the table has slots is
 * refused (readdir returns -1) rather than truncated, because a listing that
 * silently stops half way reads exactly like a complete one.
 */
#include "fat.h"

static UINT16 le16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

/* FAT is a case-insensitive file system, so a typed component has to resolve
 * whatever spelling the entry was created with: the same rule exFAT and NTFS
 * already follow (fs/exfat/exfat.c fold()). Bytes outside ASCII are compared
 * as they are - the 8.3 name space is OEM code page, not Unicode, and folding
 * it without a code page table would be a guess. */
static UINT8 fold(UINT8 c) {
  return (c >= 'A' && c <= 'Z') ? (UINT8)(c - 'A' + 'a') : c;
}

static int str_ieq(const char *a, const char *b) {
  UINTN i = 0;

  for (;; i++) {
    if (fold((UINT8)a[i]) != fold((UINT8)b[i])) {
      return 0;
    }
    if (a[i] == '\0') {
      return 1;
    }
  }
}

/* Read `len` bytes at an arbitrary byte offset, aligning each transfer to
 * the device's real logical block size. */
static int dev_read_bytes(fat_fs_t *fs, UINT64 byte_off, void *dst,
                          UINTN len) {
  UINT8  *out = (UINT8 *)dst;
  UINT32  block_bytes = fs->spb * 512u;

  while (len > 0u) {
    UINT64 sec = byte_off / 512u;
    UINT64 aligned = sec & ~((UINT64)fs->spb - 1u);
    UINTN  inner = (UINTN)(byte_off - aligned * 512u);
    UINTN  avail = block_bytes - inner;
    UINTN  chunk = (len < avail) ? len : avail;

    if (blkdev_read(fs->dev, aligned, fs->spb, fs->bounce) != 0) {
      return -1;
    }
    memcpy(out, fs->bounce + inner, chunk);
    byte_off += chunk;
    out += chunk;
    len -= chunk;
  }
  return 0;
}

static UINT32 fat_next(fat_fs_t *fs, UINT32 clus) {
  UINT8  b[4];
  UINT64 off = (UINT64)fs->fat_start * 512u;

  memset(b, 0, sizeof(b));
  if (fs->fat_type == 12u) {
    if (dev_read_bytes(fs, off + (UINT64)clus * 3u / 2u, b, 2u) != 0) {
      return fs->eoc;
    }
    return ((clus & 1u) != 0u)
               ? (UINT32)((le16(b) >> 4) & 0x0FFFu)
               : (UINT32)(le16(b) & 0x0FFFu);
  }
  if (fs->fat_type == 16u) {
    if (dev_read_bytes(fs, off + (UINT64)clus * 2u, b, 2u) != 0) {
      return fs->eoc;
    }
    return le16(b);
  }
  if (dev_read_bytes(fs, off + (UINT64)clus * 4u, b, 4u) != 0) {
    return fs->eoc;
  }
  return le32(b) & 0x0FFFFFFFu;
}

/* Whether a FAT entry names a cluster that can actually be read next.
 *
 * The end-of-chain mark (>= eoc) is the normal stop. Two other things reach
 * this function from real media: the bad-cluster mark, which is always exactly
 * one below eoc, and a value left over from a torn update or a stale FAT that
 * points somewhere past the last cluster of the volume. Neither is a cluster.
 * A reader that keeps believing them computes an offset beyond the data area
 * and asks the device for sectors that do not exist, so one damaged directory
 * chain turns a listing into an I/O error instead of showing what survived.
 *
 * The bad mark never has to be tested for on its own: FAT32 tops out at
 * 0x0FFFFFF5 clusters, so the highest cluster that can exist is 0x0FFFFFF6 and
 * a bad mark of 0x0FFFFFF7 is always past max_cluster (FAT12/16 likewise). */
static int chain_done(fat_fs_t *fs, UINT32 clus) {
  return (clus < 2u || clus >= fs->eoc || clus > fs->max_cluster) ? 1 : 0;
}

/* How many distinct clusters a chain visits before it ends or repeats.
 *
 * A chain is a singly linked list whose nodes are the FAT entries, so a walk
 * that only follows it has no way to notice a loop: a directory whose last
 * cluster links back to an earlier one makes the scan read the same sectors
 * for ever, and re-list the same files until the node table fills up. Floyd's
 * algorithm finds the loop with two pointers and no extra memory, and its
 * first step `mu` is exactly how much of the chain is still traversable, so a
 * damaged chain is shown once instead of endlessly. A straight chain just
 * counts to its end; the volume's cluster count bounds both walks. */
static UINT32 chain_span(fat_fs_t *fs, UINT32 start) {
  UINT32 slow;
  UINT32 fast;
  UINT32 steps;
  UINT32 n;

  if (chain_done(fs, start) != 0) {
    return 0u;
  }
  slow = start;
  fast = start;
  for (steps = 0u; steps <= fs->cluster_count; steps++) {
    slow = fat_next(fs, slow);
    fast = fat_next(fs, fast);
    if (chain_done(fs, fast) != 0) {
      break; /* the chain ends: no loop */
    }
    fast = fat_next(fs, fast);
    if (chain_done(fs, fast) != 0) {
      break;
    }
    if (slow == fast) {
      /* Inside the loop. Walk once more from the head to find where the loop
       * starts, then once around it for its length. */
      UINT32 mu = 0u;
      UINT32 lam = 1u;

      slow = start;
      while (slow != fast && mu <= fs->cluster_count) {
        slow = fat_next(fs, slow);
        fast = fat_next(fs, fast);
        mu++;
      }
      fast = fat_next(fs, slow);
      while (fast != slow && lam <= fs->cluster_count) {
        fast = fat_next(fs, fast);
        lam++;
      }
      return mu + lam;
    }
  }
  n = 0u;
  while (chain_done(fs, start) == 0 && n <= fs->cluster_count) {
    start = fat_next(fs, start);
    n++;
  }
  return n;
}

static UINT64 cluster_offset(fat_fs_t *fs, UINT32 clus) {
  return ((UINT64)fs->data_start +
          (UINT64)(clus - 2u) * fs->sec_per_clus) * 512u;
}

int fat_mount(fat_fs_t *fs, blkdev_t *dev) {
  UINT8  bpb[512];
  UINT32 total;
  UINT32 data_secs;
  UINT32 clusters;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->spb = blkdev_sectors_per_block(dev);
  if (fs->spb == 0u || fs->spb > BLKDEV_BLOCK_MAX / 512u) {
    return -1;
  }
  if (dev_read_bytes(fs, 0, bpb, sizeof(bpb)) != 0) {
    return -1;
  }
  fs->bytes_per_sec = le16(bpb + 11);
  if (fs->bytes_per_sec != 512u) {
    return -1; /* the ESP and USB media this reader targets are 512n */
  }
  fs->sec_per_clus = bpb[13];
  fs->reserved = le16(bpb + 14);
  fs->num_fats = bpb[16];
  fs->root_entries = le16(bpb + 17);
  fs->fat_size = le16(bpb + 22);
  if (fs->fat_size == 0u) {
    fs->fat_size = le32(bpb + 36);
  }
  total = le16(bpb + 19);
  if (total == 0u) {
    total = le32(bpb + 32);
  }
  if (total == 0u || (UINT64)total > dev->sector_count) {
    total = (UINT32)dev->sector_count;
  }
  fs->root_cluster = le32(bpb + 44);
  if (fs->sec_per_clus == 0u || fs->reserved == 0u ||
      fs->num_fats == 0u || fs->fat_size == 0u) {
    return -1;
  }
  if ((bpb[510] != 0x55u || bpb[511] != 0xAAu) &&
      memcmp(bpb + 54, "FAT", 3) != 0 &&
      memcmp(bpb + 82, "FAT", 3) != 0) {
    /* A superfloppy without the boot signature is still a FAT volume if
     * its BPB carries a FAT type string. */
    return -1;
  }
  fs->root_dir_sectors =
      (fs->root_entries * 32u + fs->bytes_per_sec - 1u) /
      fs->bytes_per_sec;
  fs->fat_start = fs->reserved;
  fs->root_dir_start = fs->fat_start + fs->num_fats * fs->fat_size;
  fs->data_start = fs->root_dir_start + fs->root_dir_sectors;
  if (fs->data_start >= total) {
    return -1;
  }
  data_secs = total - fs->data_start;
  clusters = data_secs / fs->sec_per_clus;
  if (clusters == 0u) {
    return -1; /* a data area with no cluster cannot hold a root directory */
  }
  fs->cluster_count = clusters;
  fs->max_cluster = clusters + 1u; /* cluster numbers start at 2 */
  if (clusters < 4085u) {
    fs->fat_type = 12u;
    fs->eoc = 0x0FF8u;
  } else if (clusters < 65525u) {
    fs->fat_type = 16u;
    fs->eoc = 0xFFF8u;
  } else {
    fs->fat_type = 32u;
    fs->eoc = 0x0FFFFFF8u;
  }
  if (fs->fat_type == 32u && fs->root_cluster < 2u) {
    return -1;
  }

  /* Node 1 is the volume root; node 0 stays unused so 0 means "absent". */
  fs->used_nodes = 2u;
  fs->nodes[FAT_ROOT_INO].used = 1u;
  fs->nodes[FAT_ROOT_INO].is_dir = 1u;
  fs->nodes[FAT_ROOT_INO].parent = 0u;
  fs->nodes[FAT_ROOT_INO].first_cluster =
      (fs->fat_type == 32u) ? fs->root_cluster : 0u;
  fs->nodes[FAT_ROOT_INO].name[0] = '\0';
  fs->mounted = 1u;
  return 0;
}

void fat_unmount(fat_fs_t *fs) {
  if (fs != NULL) {
    fs->mounted = 0u;
    fs->dev = NULL;
  }
}

/* Spell one 8.3 entry the way the media records it.
 *
 * The name is stored upper-cased, and the case it was created with lives in
 * the VT-NTRes byte (offset 12): 0x08 lower-cases the base, 0x10 the
 * extension. Every mainstream writer sets it (Windows, macOS, Linux vfat), so
 * ignoring it shows "README.TXT" for the file the same stick shows as
 * "readme.txt" everywhere else.
 *
 * A first byte of 0x05 stands for 0xE5: 0xE5 in that position would read as
 * "deleted entry", so FAT escapes it. */
static void decode_83(const UINT8 *e, char *out) {
  UINTN i;
  UINTN n = 0;
  UINT8 ntres = e[12];

  for (i = 0; i < 8u && e[i] != ' '; i++) {
    UINT8 c = (i == 0u && e[0] == 0x05u) ? 0xE5u : e[i];

    if ((ntres & 0x08u) != 0u) {
      c = fold(c);
    }
    out[n++] = (char)c;
  }
  if (e[8] != ' ') {
    out[n++] = '.';
    for (i = 8; i < 11u && e[i] != ' '; i++) {
      UINT8 c = e[i];

      if ((ntres & 0x10u) != 0u) {
        c = fold(c);
      }
      out[n++] = (char)c;
    }
  }
  out[n] = '\0';
}

/* ---- VFAT long names --------------------------------------------------- */

static void lfn_reset(fat_fs_t *fs) {
  fs->lfn_seq = 0u;
  fs->lfn_next = 0u;
  fs->lfn_have = 0u;
  fs->lfn_sum = 0u;
}

/* The 11-byte short name a long-name run belongs to, hashed the way the VFAT
 * spec says: a rotated one-bit sum. It is the only thing that ties a fragment
 * chain to its file, so a run left behind by a delete is not pasted onto
 * whatever entry follows it. */
static UINT8 lfn_sum_of(const UINT8 *raw) {
  UINT8 sum = 0u;
  UINTN i;

  for (i = 0; i < 11u; i++) {
    sum = (UINT8)((((sum & 1u) != 0u) ? 0x80u : 0u) + (sum >> 1) + raw[i]);
  }
  return sum;
}

/* One fragment carries 13 UTF-16 units: 5 + 6 + 2, skipping the bytes that
 * hold the sequence number, attributes and checksum. */
static void lfn_store(fat_fs_t *fs, const UINT8 *e, UINT32 seq) {
  static const UINT8 at[3]  = { 1u, 14u, 28u };
  static const UINT8 cnt[3] = { 5u, 6u, 2u };
  UINT32 k = (seq - 1u) * 13u;
  UINTN  i;
  UINTN  j;

  for (i = 0; i < 3u; i++) {
    for (j = 0; j < cnt[i]; j++, k++) {
      fs->lfn_chars[k] = (UINT16)((UINT16)e[at[i] + j * 2u] |
                                  ((UINT16)e[at[i] + j * 2u + 1u] << 8));
    }
  }
}

static void lfn_take(fat_fs_t *fs, const UINT8 *e) {
  UINT32 seq = (UINT32)(e[0] & 0x1Fu);
  UINTN  i;

  if (seq == 0u || seq > (FAT_LFN_CHARS + 12u) / 13u) {
    lfn_reset(fs); /* impossible fragment count: nothing to trust */
    return;
  }
  if ((e[0] & 0x40u) != 0u) {
    /* The highest-numbered fragment is the one written first: a run starts
     * here. Anything still half-collected is abandoned. */
    for (i = 0; i < FAT_LFN_UNITS; i++) {
      fs->lfn_chars[i] = 0xFFFFu;
    }
    fs->lfn_seq = (UINT8)seq;
    fs->lfn_sum = e[13];
    fs->lfn_have = 0u;
  } else if (fs->lfn_seq == 0u || seq != (UINT32)fs->lfn_next ||
             e[13] != fs->lfn_sum) {
    lfn_reset(fs); /* out of order or from another run */
    return;
  }
  lfn_store(fs, e, seq);
  fs->lfn_have++;
  fs->lfn_next = (UINT8)(seq - 1u);
}

/* Convert the collected run to UTF-8. Returns the byte count, or -1 when the
 * name does not fit one node slot (FAT_NAME_MAX bytes). */
static int lfn_text(fat_fs_t *fs, char *out, UINTN cap) {
  UINTN  n = 0;
  UINT32 i;

  for (i = 0; i < FAT_LFN_UNITS; i++) {
    UINT32 cp = fs->lfn_chars[i];

    if (cp == 0x0000u || cp == 0xFFFFu) {
      break; /* terminator, or the padding after it */
    }
    if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1u < FAT_LFN_UNITS &&
        fs->lfn_chars[i + 1u] >= 0xDC00u && fs->lfn_chars[i + 1u] <= 0xDFFFu) {
      cp = 0x10000u + ((cp - 0xD800u) << 10) +
           ((UINT32)fs->lfn_chars[i + 1u] - 0xDC00u);
      i++;
    } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
      cp = 0xFFFDu; /* lone surrogate: keep a printable placeholder */
    }
    if (cp < 0x80u) {
      if (n + 1u > cap) {
        return -1;
      }
      out[n++] = (char)cp;
    } else if (cp < 0x800u) {
      if (n + 2u > cap) {
        return -1;
      }
      out[n++] = (char)(0xC0u | (cp >> 6));
      out[n++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
      if (n + 3u > cap) {
        return -1;
      }
      out[n++] = (char)(0xE0u | (cp >> 12));
      out[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[n++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
      if (n + 4u > cap) {
        return -1;
      }
      out[n++] = (char)(0xF0u | (cp >> 18));
      out[n++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
      out[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[n++] = (char)(0x80u | (cp & 0x3Fu));
    }
  }
  if (n == 0u) {
    return -1;
  }
  out[n] = '\0';
  return (int)n;
}

/* Name of a short entry, preferring the long-name run in front of it. A run
 * is only believed when every fragment arrived, in order, and its checksum
 * matches this entry's 8.3 name - the same rule Windows applies when it
 * decides a stray fragment chain belongs to nobody. */
static int lfn_name(fat_fs_t *fs, const UINT8 *e, char *out) {
  if (fs->lfn_seq == 0u || fs->lfn_have != fs->lfn_seq ||
      lfn_sum_of(e) != fs->lfn_sum) {
    return 0;
  }
  return lfn_text(fs, out, FAT_NAME_MAX) > 0 ? 1 : 0;
}

/* Returns 1 when the 0x00 end-of-directory marker is reached, 0 to keep
 * scanning, and -1 when the node table has no room left for another entry.
 *
 * The table is the only place a name can live (inode numbers are indices into
 * it), so a full table is the end of what this reader can describe. Dropping
 * the rest and returning success made `ls` show the first 126 names of a
 * 200-file directory with exit code 0 and `cp -r` copy 126 files of 200.
 * FAT keeps a fixed table because an inode number is its index; exFAT, which
 * has the same property, now grows its table on the heap instead. */
static int scan_sector(fat_fs_t *fs, UINT32 dir, const UINT8 *sec) {
  UINTN i;

  for (i = 0; i < 16u; i++) {
    const UINT8 *e = sec + i * 32u;
    UINT32 clus;
    UINT32 ino;
    char   name[FAT_NAME_MAX + 1u];

    if (e[0] == 0x00u) {
      lfn_reset(fs);
      return 1;
    }
    if (e[0] == 0xE5u) {
      lfn_reset(fs); /* deleted, whether or not it was a long-name fragment */
      continue;
    }
    if ((e[11] & 0x3Fu) == 0x0Fu) {
      lfn_take(fs, e);
      continue;
    }
    if ((e[11] & 0x08u) != 0u || e[0] == '.') {
      lfn_reset(fs); /* volume label, or the directory's own "." / ".." */
      continue;
    }
    if (lfn_name(fs, e, name) == 0) {
      decode_83(e, name);
    }
    lfn_reset(fs);
    if (name[0] == '\0') {
      continue; /* an all-space 8.3 field is not a name */
    }
    if (fs->used_nodes >= FAT_MAX_NODES) {
      return -1; /* table full; see the note above */
    }
    clus = (UINT32)le16(e + 26);
    if (fs->fat_type == 32u) {
      clus |= (UINT32)le16(e + 20) << 16;
    }
    ino = fs->used_nodes++;
    fs->nodes[ino].used = 1u;
    fs->nodes[ino].parent = dir;
    fs->nodes[ino].first_cluster = clus;
    fs->nodes[ino].size = le32(e + 28);
    fs->nodes[ino].is_dir = (UINT8)((e[11] & 0x10u) != 0u);
    fs->nodes[ino].scanned = 0u;
    {
      UINTN k;
      for (k = 0; k + 1u < sizeof(fs->nodes[ino].name) && name[k] != '\0';
           k++) {
        fs->nodes[ino].name[k] = name[k];
      }
      fs->nodes[ino].name[k] = '\0';
    }
  }
  return 0;
}

/* Undo the nodes a failed scan appended. A retry has to start from the same
 * table it would have started from, or every file the prefix named is added a
 * second time and the listing shows it twice. */
static void scan_rollback(fat_fs_t *fs, UINT32 dir, UINT32 mark) {
  while (fs->used_nodes > mark) {
    fs->used_nodes--;
    memset(&fs->nodes[fs->used_nodes], 0, sizeof(fs->nodes[0]));
  }
  fs->nodes[dir].scanned = 0u; /* let a later call try again */
}

/* Report a directory this reader cannot describe in full, then undo it.
 * The log is capped: one big directory asked for by `ls`, `find` and a shell
 * completion would otherwise print the same line for every call. */
static int scan_refused(fat_fs_t *fs, UINT32 dir, UINT32 mark) {
  static UINT32 reported;

  if (reported < 8u) {
    reported++;
    kputs("[FAT] node table full; directory listing refused\n");
  }
  scan_rollback(fs, dir, mark);
  return -1;
}

static int fat_scan_dir(fat_fs_t *fs, UINT32 dir) {
  UINT8  sec[512];
  UINT32 clus;
  UINT32 s;
  UINT32 span;
  UINT32 mark;

  if (dir == 0u || dir >= FAT_MAX_NODES || !fs->nodes[dir].used ||
      !fs->nodes[dir].is_dir) {
    return -1;
  }
  if (fs->nodes[dir].scanned != 0u) {
    return 0; /* already materialised */
  }
  fs->nodes[dir].scanned = 1u; /* set first: a cycle cannot recurse */
  mark = fs->used_nodes;
  lfn_reset(fs);               /* no fragment run may leak across directories */
  if (fs->fat_type != 32u && fs->nodes[dir].first_cluster == 0u) {
    for (s = 0; s < fs->root_dir_sectors; s++) {
      int rc;

      if (dev_read_bytes(fs, (UINT64)(fs->root_dir_start + s) * 512u,
                         sec, sizeof(sec)) != 0) {
        scan_rollback(fs, dir, mark);
        return -1;
      }
      rc = scan_sector(fs, dir, sec);
      if (rc < 0) {
        return scan_refused(fs, dir, mark);
      }
      if (rc != 0) {
        break;
      }
    }
    return 0;
  }
  clus = fs->nodes[dir].first_cluster;
  /* No chain is longer than the volume has clusters, and the distinct clusters
   * of a chain that loops back on itself is what can still be shown. Without
   * this bound a FAT that links a directory onto an earlier cluster - the shape
   * a half-finished repair leaves behind - spins here forever, because a cyclic
   * chain never reaches an end-of-directory marker. */
  span = chain_span(fs, clus);
  while (span != 0u && chain_done(fs, clus) == 0) {
    int ended = 0;

    span--;
    for (s = 0; s < fs->sec_per_clus; s++) {
      int rc;

      if (dev_read_bytes(fs, cluster_offset(fs, clus) + (UINT64)s * 512u,
                         sec, sizeof(sec)) != 0) {
        /* Leave the directory unscanned, and drop what the prefix collected:
         * reporting it as the whole directory hides every later file. */
        scan_rollback(fs, dir, mark);
        return -1;
      }
      rc = scan_sector(fs, dir, sec);
      if (rc < 0) {
        return scan_refused(fs, dir, mark);
      }
      if (rc != 0) {
        ended = 1;
        break;
      }
    }
    if (ended != 0) {
      break;
    }
    clus = fat_next(fs, clus);
  }
  return 0;
}

UINT32 fat_lookup(fat_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 i;

  if (fs == NULL || !fs->mounted || name == NULL) {
    return 0;
  }
  if (fat_scan_dir(fs, dir) != 0) {
    return 0;
  }
  for (i = 1; i < fs->used_nodes; i++) {
    if (fs->nodes[i].used && fs->nodes[i].parent == dir &&
        str_ieq(fs->nodes[i].name, name)) {
      return i;
    }
  }
  return 0;
}

int fat_readdir(fat_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  UINT32 i;

  if (fs == NULL || cb == NULL || fat_scan_dir(fs, dir) != 0) {
    return -1;
  }
  for (i = 1; i < fs->used_nodes; i++) {
    if (fs->nodes[i].used && fs->nodes[i].parent == dir) {
      cb(arg, i, fs->nodes[i].name);
    }
  }
  return 0;
}

int fat_stat(fat_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  if (fs == NULL || ino == 0u || ino >= fs->used_nodes ||
      !fs->nodes[ino].used) {
    return -1;
  }
  if (size != NULL) {
    *size = fs->nodes[ino].is_dir ? 0u : (UINT64)fs->nodes[ino].size;
  }
  if (mode != NULL) {
    *mode = fs->nodes[ino].is_dir ? VFS_MODE_DIR : VFS_MODE_FILE;
  }
  return 0;
}

/* Free/total bytes on the volume.
 *
 * `SYS_STATFS` -> `vfs_space_path()` -> `vfs_fs_t::statfs` is how `df`, the
 * file manager's status line and any "is there room" check ask. NovusFS and
 * ext4 answer from a counter in their superblock; FAT has no such counter, so
 * the answer is the number of zero entries in the allocation table. Missing
 * this hook meant every FAT volume - every ESP and USB stick - answered
 * "unknown", even though a Windows machine on the same stick answers at once.
 *
 * The scan walks the first FAT in windows and decodes the entries by width:
 * FAT32 and FAT16 in 512-byte sectors, FAT12 in three-sector windows because
 * its 12-bit entries straddle byte and sector boundaries. Only the entries
 * that name a data cluster (2 .. cluster_count + 1) are counted; the copies of
 * FAT12/16 entries above the volume's cluster count are reserved marks, not
 * free space. A FAT that cannot be read returns -1: "unknown" must not be
 * reported as "0 free".
 */
int fat_statfs(fat_fs_t *fs, UINT64 *total, UINT64 *free_bytes,
               const char **fstype) {
  UINT8  win[3u * 512u];
  UINT32 clus_bytes;
  UINT32 free_clus = 0u;
  UINT32 sector;
  UINT32 last;

  if (fs == NULL || fs->mounted == 0u || fs->sec_per_clus == 0u ||
      fs->cluster_count == 0u || fs->fat_size == 0u) {
    return -1;
  }
  clus_bytes = fs->sec_per_clus * fs->bytes_per_sec;
  /* Cluster numbers run 2 .. max_cluster inclusive (max_cluster is
   * cluster_count + 1), which is the same range fat_chain_ok() accepts. */
  last = fs->max_cluster + 1u;
  sector = 0u;
  while (sector < fs->fat_size) {
    UINT32 n = fs->fat_size - sector;
    UINT32 i;

    if (fs->fat_type == 12u) {
      UINT32 entries;

      if (n > 3u) n = 3u;
      if (dev_read_bytes(fs, ((UINT64)fs->fat_start + sector) * 512u, win,
                         (UINTN)n * 512u) != 0) {
        return -1;
      }
      /* Each 3-byte group holds two 12-bit entries: group g is clusters 2g
       * and 2g+1, which is why the window is a multiple of three sectors. */
      entries = n * 512u / 3u;
      for (i = 0u; i < entries; i++) {
        UINT32 c0 = (UINT32)(((UINT64)sector * 512u / 3u + i) * 2u);
        UINT32 v0 = (UINT32)win[i * 3u] | ((UINT32)win[i * 3u + 1u] << 8);
        UINT32 v1 = ((UINT32)win[i * 3u + 1u] >> 4) |
                    ((UINT32)win[i * 3u + 2u] << 4);

        if (c0 >= 2u && c0 < last && (v0 & 0x0FFFu) == 0u) free_clus++;
        if (c0 + 1u >= 2u && c0 + 1u < last && (v1 & 0x0FFFu) == 0u) {
          free_clus++;
        }
      }
      sector += n;
      continue;
    }

    if (dev_read_bytes(fs, ((UINT64)fs->fat_start + sector) * 512u, win,
                       512u) != 0) {
      return -1;
    }
    if (fs->fat_type == 16u) {
      for (i = 0u; i < 256u; i++) {
        UINT32 c = sector * 256u + i;

        if (c >= 2u && c < last && le16(win + i * 2u) == 0u) free_clus++;
      }
    } else {
      for (i = 0u; i < 128u; i++) {
        UINT32 c = sector * 128u + i;

        if (c >= 2u && c < last && (le32(win + i * 4u) & 0x0FFFFFFFu) == 0u) {
          free_clus++;
        }
      }
    }
    sector++;
  }
  if (total != NULL) {
    *total = (UINT64)fs->cluster_count * (UINT64)clus_bytes;
  }
  if (free_bytes != NULL) {
    *free_bytes = (UINT64)((free_clus > fs->cluster_count) ? fs->cluster_count
                                                          : free_clus) *
                  (UINT64)clus_bytes;
  }
  if (fstype != NULL) {
    *fstype = (fs->fat_type == 32u) ? "fat32"
              : (fs->fat_type == 16u) ? "fat16" : "fat12";
  }
  return 0;
}

INT64 fat_read(fat_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len) {
  UINT8  *out = (UINT8 *)buf;
  UINT64  skip = off;
  UINT64  pos = 0u; /* file offset where `clus` starts */
  UINT32  clus;
  UINT32  clus_bytes;
  UINT32  guard;
  UINTN   done = 0;

  if (fs == NULL || ino == 0u || ino >= fs->used_nodes ||
      !fs->nodes[ino].used || fs->nodes[ino].is_dir || buf == NULL) {
    return -1;
  }
  if (off >= (UINT64)fs->nodes[ino].size) {
    return 0;
  }
  if ((UINT64)len > (UINT64)fs->nodes[ino].size - off) {
    len = (UINT32)((UINT64)fs->nodes[ino].size - off);
  }
  clus = fs->nodes[ino].first_cluster;
  clus_bytes = fs->sec_per_clus * 512u;
  /* A reader that asks for one 4 KiB block at a time (every FS syscall does)
   * would otherwise walk from the first cluster on every call, which is
   * quadratic in the file size. Continue from the cluster the previous call
   * stopped at when this request starts inside it; anything else (another
   * file, a backwards seek) falls back to the walk from the head. The volume
   * is read-only, so a cached cluster cannot go stale under the reader. */
  if (fs->cur_ino == ino && fs->cur_off <= off &&
      off - fs->cur_off < (UINT64)clus_bytes) {
    clus = fs->cur_clus;
    pos = fs->cur_off;
    skip = off - fs->cur_off;
  }
  /* Same bound as the directory walk: a chain cannot be longer than the
   * volume, so a cycle ends the read instead of repeating clusters. */
  guard = fs->cluster_count;
  while (done < len && guard != 0u && chain_done(fs, clus) == 0) {
    UINTN chunk;

    guard--;
    if (skip >= (UINT64)clus_bytes) {
      skip -= clus_bytes;
      pos += clus_bytes;
      clus = fat_next(fs, clus);
      continue;
    }
    chunk = (UINTN)((UINT64)clus_bytes - skip);
    if (chunk > len - done) {
      chunk = len - done;
    }
    if (dev_read_bytes(fs, cluster_offset(fs, clus) + skip,
                       out + done, chunk) != 0) {
      return -1;
    }
    done += chunk;
    skip = 0;
    pos += clus_bytes;
    clus = fat_next(fs, clus);
  }
  fs->cur_ino = ino;
  fs->cur_off = pos;
  fs->cur_clus = clus;
  return (INT64)done;
}

/* ------------------------------------------------------------------ */
/* Debug-only FAT32 writer.                                            */
/*                                                                    */
/* The VFS adapter above stays read-only. These helpers exist so a     */
/* debug image can put a crash bundle on a specifically labelled FAT32  */
/* volume without going through NovusFS or the allocator. Everything   */
/* uses caller-owned static buffers and whole-block read-modify-write   */
/* transfers, which is also safe on 4Kn media.                          */
/* ------------------------------------------------------------------ */

static UINT8 g_fat_wr_sec[512];
static UINT8 g_fat_wr_fat[512];
static UINT8 g_fat_wr_zero[512];

static int dev_write_bytes(fat_fs_t *fs, UINT64 byte_off, const void *src,
                           UINTN len) {
  const UINT8 *in = (const UINT8 *)src;
  UINT32 block_bytes = fs->spb * 512u;

  while (len > 0u) {
    UINT64 sec = byte_off / 512u;
    UINT64 aligned = sec & ~((UINT64)fs->spb - 1u);
    UINTN inner = (UINTN)(byte_off - aligned * 512u);
    UINTN avail = block_bytes - inner;
    UINTN chunk = (len < avail) ? len : avail;

    if (blkdev_read(fs->dev, aligned, fs->spb, fs->bounce) != 0) {
      return -1;
    }
    memcpy(fs->bounce + inner, in, chunk);
    if (blkdev_write(fs->dev, aligned, fs->spb, fs->bounce) != 0) {
      return -1;
    }
    byte_off += chunk;
    in += chunk;
    len -= chunk;
  }
  return 0;
}

/* Read the volume label from the root directory. FAT keeps it in an 8.3
 * entry with attribute 0x08; FAT32 roots are a cluster chain, FAT12/16
 * roots are a fixed sector range. */
int fat_volume_label(fat_fs_t *fs, char out[12]) {
  UINT64 base;
  UINT32 i;

  if (fs == NULL || !fs->mounted || out == NULL) {
    return -1;
  }
  memset(out, 0, 12u);
  if (fs->fat_type == 32u) {
    if (chain_done(fs, fs->root_cluster) != 0) {
      return -1;
    }
    base = cluster_offset(fs, fs->root_cluster);
  } else {
    base = (UINT64)fs->root_dir_start * 512u;
  }
  if (dev_read_bytes(fs, base, g_fat_wr_sec, sizeof(g_fat_wr_sec)) != 0) {
    return -1;
  }
  for (i = 0u; i < 16u; i++) {
    const UINT8 *e = g_fat_wr_sec + i * 32u;
    UINT32 n = 0u;
    UINT32 j;

    if (e[0] == 0x00u) {
      return -1;
    }
    if (e[0] == 0xE5u || (e[11] & 0x08u) == 0u) {
      continue;
    }
    for (j = 0u; j < 11u; j++) {
      UINT8 c = e[j];

      if (c == 0x05u) {
        c = 0xE5u;
      }
      if (c != 0x20u) {
        out[n++] = (char)c;
      }
    }
    out[n] = '\0';
    return 0;
  }
  return -1;
}

static int fat32_entry_set(fat_fs_t *fs, UINT32 clus, UINT32 value) {
  UINT8 b[4];
  UINT32 copy;
  UINT32 old;

  if (clus < 2u || clus >= fs->max_cluster) {
    return -1;
  }
  for (copy = 0u; copy < fs->num_fats; copy++) {
    UINT64 off = (UINT64)(fs->fat_start + copy * fs->fat_size) * 512u +
                 (UINT64)clus * 4u;

    if (dev_read_bytes(fs, off, b, sizeof(b)) != 0) {
      return -1;
    }
    old = le32(b);
    value = (old & 0xF0000000u) | (value & 0x0FFFFFFFu);
    b[0] = (UINT8)(value & 0xFFu);
    b[1] = (UINT8)((value >> 8) & 0xFFu);
    b[2] = (UINT8)((value >> 16) & 0xFFu);
    /* Bits 28..31 of a FAT32 entry are reserved and belong to whatever wrote
     * the volume, so a read-modify-write must put them back. Masking this byte
     * with 0x0F cleared them instead: `value` already carries `old`'s nibble
     * from the line above, and the mask threw it away again. */
    b[3] = (UINT8)((value >> 24) & 0xFFu);
    if (dev_write_bytes(fs, off, b, sizeof(b)) != 0) {
      return -1;
    }
  }
  return 0;
}

static int fat32_cluster_alloc(fat_fs_t *fs, UINT32 *out) {
  UINT32 sec;

  if (out == NULL || fs->fat_size == 0u) {
    return -1;
  }
  for (sec = 0u; sec < fs->fat_size; sec++) {
    UINT32 i;

    if (dev_read_bytes(fs, (UINT64)(fs->fat_start + sec) * 512u,
                       g_fat_wr_fat, sizeof(g_fat_wr_fat)) != 0) {
      return -1;
    }
    for (i = 0u; i < 128u; i++) {
      UINT32 clus = sec * 128u + i;

      if (clus < 2u || clus >= fs->max_cluster) {
        continue;
      }
      /* Only the low 28 bits say "free": 0x00000000 and 0xF0000000 are both
       * unused clusters to every other FAT implementation, and a volume whose
       * reserved nibble is set (a formatter that leaves 0xF there, or a chain
       * touched by a driver that does not maintain those bits) looked full to
       * this scan - fat_write_file() then gave up with the whole disk empty. */
      if ((le32(g_fat_wr_fat + i * 4u) & 0x0FFFFFFFu) != 0u) {
        continue;
      }
      if (fat32_entry_set(fs, clus, fs->eoc) != 0) {
        return -1;
      }
      *out = clus;
      return 0;
    }
  }
  return -1;
}

static int fat32_chain_free(fat_fs_t *fs, UINT32 clus) {
  UINT32 guard = fs->cluster_count;

  while (clus >= 2u && clus < fs->eoc && clus < fs->max_cluster &&
         guard != 0u) {
    UINT32 next = fat_next(fs, clus);

    guard--;
    if (fat32_entry_set(fs, clus, 0u) != 0) {
      return -1;
    }
    if (next == clus) {
      break;
    }
    clus = next;
  }
  return 0;
}

/* Encode a 8.3 name. The crash bundle uses fixed ASCII names, so no code
 * page translation is needed here. */
static int fat_encode_83(const char *name, UINT8 out[11]) {
  UINT32 i = 0u;
  UINT32 base = 0u;
  UINT32 ext = 0u;
  int in_ext = 0;

  if (name == NULL || out == NULL || name[0] == '\0') {
    return -1;
  }
  memset(out, ' ', 11u);
  for (; name[i] != '\0'; i++) {
    UINT8 c = (UINT8)name[i];

    if (c == '.') {
      if (in_ext != 0 || base == 0u) {
        return -1;
      }
      in_ext = 1;
      continue;
    }
    if (c >= 'a' && c <= 'z') {
      c = (UINT8)(c - 'a' + 'A');
    }
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
          c == '-' || c == '$' || c == '~' || c == '!' || c == '#' ||
          c == '%' || c == '&' || c == '@' || c == '^' || c == '{' ||
          c == '}')) {
      return -1;
    }
    if (in_ext != 0) {
      if (ext >= 3u) {
        return -1;
      }
      out[8u + ext++] = c;
    } else {
      if (base >= 8u) {
        return -1;
      }
      out[base++] = c;
    }
  }
  return (base == 0u) ? -1 : 0;
}

/* Create or replace one file in the FAT32 root directory. The caller must
 * mount a writable FAT32 volume first. */
int fat_write_file(fat_fs_t *fs, const char *name, const void *data,
                   UINT32 len) {
  UINT8 name83[11];
  UINT64 entry_off = 0u;
  UINT64 free_off = 0u;
  UINT32 old_clus = 0u;
  UINT32 first = 0u;
  UINT32 prev = 0u;
  UINT32 clus;
  UINT32 guard;
  UINT32 bytes_per_clus;
  UINT32 need;
  UINT32 written;
  UINT32 remain;
  const UINT8 *src = (const UINT8 *)data;
  int found = 0;
  int have_free = 0;
  int stop = 0;
  UINT8 dir_entry[32];

  if (fs == NULL || !fs->mounted || fs->fat_type != 32u ||
      data == NULL || fat_encode_83(name, name83) != 0) {
    return -1;
  }

  /* Locate an existing entry and the first free slot in one root walk. */
  clus = fs->root_cluster;
  guard = fs->cluster_count;
  while (stop == 0 && guard != 0u && chain_done(fs, clus) == 0) {
    UINT32 s;

    guard--;
    for (s = 0u; s < fs->sec_per_clus && stop == 0; s++) {
      UINT64 sec_off = cluster_offset(fs, clus) + (UINT64)s * 512u;
      UINT32 i;

      if (dev_read_bytes(fs, sec_off, g_fat_wr_sec,
                         sizeof(g_fat_wr_sec)) != 0) {
        return -1;
      }
      for (i = 0u; i < 16u; i++) {
        const UINT8 *e = g_fat_wr_sec + i * 32u;
        UINT64 at = sec_off + (UINT64)i * 32u;

        if (e[0] == 0x00u) {
          if (have_free == 0) {
            free_off = at;
            have_free = 1;
          }
          stop = 1;
          break;
        }
        if (e[0] == 0xE5u) {
          if (have_free == 0) {
            free_off = at;
            have_free = 1;
          }
          continue;
        }
        if ((e[11] & 0x08u) != 0u || e[0] == '.') {
          continue;
        }
        if (memcmp(e, name83, sizeof(name83)) == 0) {
          found = 1;
          entry_off = at;
          old_clus = (UINT32)le16(e + 26) |
                     ((UINT32)le16(e + 20) << 16);
        }
      }
    }
    clus = fat_next(fs, clus);
  }

  if (found == 0 && have_free == 0) {
    /* The root directory has no free slot: extend its chain by one cluster. */
    UINT32 last = fs->root_cluster;
    UINT32 fresh;

    guard = fs->cluster_count;
    while (guard != 0u) {
      UINT32 next = fat_next(fs, last);

      guard--;
      if (chain_done(fs, next) != 0) {
        break;
      }
      last = next;
    }
    if (fat32_cluster_alloc(fs, &fresh) != 0 ||
        fat32_entry_set(fs, last, fresh) != 0) {
      return -1;
    }
    {
      UINT32 z;

      for (z = 0u; z < fs->sec_per_clus; z++) {
        if (dev_write_bytes(fs, cluster_offset(fs, fresh) + (UINT64)z * 512u,
                            g_fat_wr_zero, sizeof(g_fat_wr_zero)) != 0) {
          return -1;
        }
      }
    }
    free_off = cluster_offset(fs, fresh);
    have_free = 1;
  }
  entry_off = (found != 0) ? entry_off : free_off;

  /* The new image is built BEFORE the old chain is touched. Freeing the old
   * chain first - which this used to do - turned every failed rewrite into
   * silent data loss: the directory entry kept naming clusters that were
   * already back on the free list, so a full volume (or one device write that
   * answered -1) left the file pointing at blocks the next allocation handed
   * out again. The old clusters are released only after the new directory
   * entry is on the medium, and anything allocated here is given back on the
   * way out so a failed write does not leak space. */
  bytes_per_clus = fs->sec_per_clus * 512u;
  need = (len + bytes_per_clus - 1u) / bytes_per_clus;
  for (written = 0u; written < need; written++) {
    UINT32 next;

    if (fat32_cluster_alloc(fs, &next) != 0) {
      (VOID)fat32_chain_free(fs, first);
      return -1;
    }
    if (first == 0u) {
      first = next;
    } else if (fat32_entry_set(fs, prev, next) != 0) {
      (VOID)fat32_chain_free(fs, first);
      return -1;
    }
    prev = next;
  }

  clus = first;
  remain = len;
  guard = fs->cluster_count;
  while (remain > 0u && guard != 0u && chain_done(fs, clus) == 0) {
    UINT32 s;

    guard--;
    for (s = 0u; s < fs->sec_per_clus && remain > 0u; s++) {
      UINT64 at = cluster_offset(fs, clus) + (UINT64)s * 512u;
      UINTN chunk = (remain > 512u) ? 512u : (UINTN)remain;

      if (chunk == 512u) {
        if (dev_write_bytes(fs, at, src, chunk) != 0) {
          (VOID)fat32_chain_free(fs, first);
          return -1;
        }
      } else {
        memset(g_fat_wr_zero, 0, sizeof(g_fat_wr_zero));
        memcpy(g_fat_wr_zero, src, chunk);
        if (dev_write_bytes(fs, at, g_fat_wr_zero,
                            sizeof(g_fat_wr_zero)) != 0) {
          (VOID)fat32_chain_free(fs, first);
          return -1;
        }
      }
      src += chunk;
      remain -= chunk;
    }
    clus = fat_next(fs, clus);
  }
  if (remain != 0u) {
    (VOID)fat32_chain_free(fs, first);
    return -1;
  }

  memset(dir_entry, 0, sizeof(dir_entry));
  memcpy(dir_entry, name83, sizeof(name83));
  dir_entry[11] = 0x20u;
  dir_entry[20] = (UINT8)((first & 0xFFFF0000u) >> 16);
  dir_entry[21] = (UINT8)((first & 0xFF000000u) >> 24);
  dir_entry[26] = (UINT8)(first & 0xFFu);
  dir_entry[27] = (UINT8)((first >> 8) & 0xFFu);
  dir_entry[28] = (UINT8)(len & 0xFFu);
  dir_entry[29] = (UINT8)((len >> 8) & 0xFFu);
  dir_entry[30] = (UINT8)((len >> 16) & 0xFFu);
  dir_entry[31] = (UINT8)((len >> 24) & 0xFFu);
  if (dev_write_bytes(fs, entry_off, dir_entry, sizeof(dir_entry)) != 0) {
    (VOID)fat32_chain_free(fs, first);
    return -1;
  }
  /* The entry now names the new chain, so the old one can go. A rewrite needs
   * room for both chains at once; that is the price of never publishing an
   * entry whose clusters were already released. */
  if (found != 0 && old_clus >= 2u && fat32_chain_free(fs, old_clus) != 0) {
    return -1;
  }
  (void)blkdev_flush(fs->dev);
  return 0;
}
