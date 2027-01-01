/* exFAT 1.x read/write support, Microsoft specification sections 3, 4 and 7. */
#include "exfat.h"
#include "gpt.h"
#include "heap.h"

#define EXFAT_ROOT 1u
#define EXFAT_EOC 0xFFFFFFFFu
/* How much of one directory a single listing may walk. The root has no
 * recorded size (its chain carries none), so it always runs to this window; a
 * directory whose entries continue past the window is refused rather than
 * listed in part. The host test shrinks it to make that refusal reachable. */
#ifndef EXFAT_DIR_LIMIT
#define EXFAT_DIR_LIMIT (4u * 1024u * 1024u)
#endif

/* The up-case table covers 65536 units of two bytes, so 128 KiB is its hard
 * ceiling and the real ones are about 6 KiB. It used to be checked against the
 * directory window, which answers a different question: a table is not a
 * directory, and the window must be free to be small. */
#define EXFAT_UPCASE_BYTES (128u * 1024u)

static UINT16 le16(const UINT8 *p) {
  return (UINT16)(p[0] | ((UINT32)p[1] << 8));
}

static UINT32 le32(const UINT8 *p) {
  return (UINT32)le16(p) | ((UINT32)le16(p + 2) << 16);
}

static UINT64 le64(const UINT8 *p) {
  return (UINT64)le32(p) | ((UINT64)le32(p + 4) << 32);
}

static int signature(const UINT8 *boot) {
  return memcmp(boot + 3, "EXFAT   ", 8) == 0;
}

static int find_volume(blkdev_t *dev, UINT64 *start, UINT64 *count) {
  static const UINT8 basic[16] = {
      0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
      0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
  UINT8 boot[BLKDEV_BLOCK_MAX];
  UINT32 spb = blkdev_sectors_per_block(dev);
  int protective = 0;

  if (spb == 0u || spb > sizeof(boot) / 512u ||
      blkdev_read(dev, 0, spb, boot) != 0) return -1;
  if (signature(boot)) {
    *start = 0;
    *count = dev->sector_count;
    return 0;
  }
  if (le16(boot + 510) != 0xaa55u ||
      (dev->flags & BLKDEV_FLAG_PARTITION) != 0u) return -1;
  for (UINT32 i = 0; i < 4u; i++) {
    const UINT8 *e = boot + 446u + i * 16u;

    if (e[4] == 0xeeu) protective = 1;
  }
  if (protective) {
    gpt_table_t gpt;
    if (gpt_read(dev, &gpt) != 0) return -1;
    for (UINTN i = 0; i < gpt.count; i++) {
      const gpt_part_t *p = &gpt.part[i];
      if (memcmp(p->type_guid, basic, sizeof(basic)) == 0 &&
          p->sector_count >= spb &&
          blkdev_read(dev, p->first_sector, spb, boot) == 0 &&
          signature(boot)) {
        *start = p->first_sector;
        *count = p->sector_count;
        return 0;
      }
    }
    return -1;
  }
  for (UINT32 i = 0; i < 4u; i++) {
    const UINT8 *e = boot + 446u + i * 16u;
    UINT64 first = (UINT64)le32(e + 8) * spb;
    UINT64 size = (UINT64)le32(e + 12) * spb;
    UINT8 probe[BLKDEV_BLOCK_MAX];

    if (e[4] == 0x07u && first != 0u && first < dev->sector_count &&
        size >= spb && size <= dev->sector_count - first &&
        blkdev_read(dev, first, spb, probe) == 0 && signature(probe)) {
      *start = first;
      *count = size;
      return 0;
    }
  }
  return -1;
}

int exfat_probe(blkdev_t *dev) {
  UINT64 start, count;
  return find_volume(dev, &start, &count) == 0;
}

static int read_sector(exfat_fs_t *fs, UINT64 sector, UINT8 *out) {
  if (sector >= fs->sectors) return -1;
  return blkdev_read(fs->dev, fs->start + sector * fs->spb, fs->spb, out);
}

static int valid_cluster(exfat_fs_t *fs, UINT32 cluster) {
  return cluster >= 2u && cluster - 2u < fs->clusters;
}

static UINT64 cluster_sector(exfat_fs_t *fs, UINT32 cluster) {
  return fs->heap + (UINT64)(cluster - 2u) * fs->cluster_sectors;
}

static int check_boot(exfat_fs_t *fs, UINT8 *sector) {
  UINT32 sum = 0;

  for (UINT32 i = 0; i < 12u; i++) {
    if (read_sector(fs, i, sector) != 0) return -1;
    if (i == 11u) {
      for (UINT32 j = 0; j < fs->sector_bytes; j += 4u)
        if (le32(sector + j) != sum) return -1;
      return 0;
    }
    if (i >= 1u && i <= 8u &&
        le32(sector + fs->sector_bytes - 4u) != 0xaa550000u) return -1;
    for (UINT32 j = 0; j < fs->sector_bytes; j++) {
      if (i == 0u && (j == 106u || j == 107u || j == 112u)) continue;
      sum = ((sum >> 1) | (sum << 31)) + sector[j];
    }
  }
  return -1;
}

/* Byte stream over a single cluster chain, with one buffered sector.
 * Brent's cycle check keeps even a corrupt chain bounded. */
typedef struct {
  exfat_fs_t *fs;
  UINT32 first;
  UINT32 cluster;
  UINT32 anchor;
  UINT32 distance;
  UINT32 interval;
  UINT64 index;
  UINT64 cached;
  UINT8 data[BLKDEV_BLOCK_MAX];
  UINT8 contiguous;
} stream_t;

static void stream_init(stream_t *s, exfat_fs_t *fs, const exfat_node_t *node) {
  s->fs = fs;
  s->first = s->cluster = s->anchor = node->first;
  s->distance = 0;
  s->interval = 1;
  s->index = 0;
  s->cached = ~0ULL;
  s->contiguous = node->contiguous;
}

static int stream_cache(stream_t *s, UINT64 sector) {
  if (sector == s->cached) return 0;
  if (read_sector(s->fs, sector, s->data) != 0) return -1;
  s->cached = sector;
  return 0;
}

/* 1 = data, 0 = end of chain, -1 = malformed or unreadable. */
static int stream_seek(stream_t *s, UINT64 index) {
  exfat_fs_t *fs = s->fs;

  if (index > fs->clusters || !valid_cluster(fs, s->cluster)) return -1;
  if (s->contiguous) {
    if (index < s->index) {
      if (!valid_cluster(fs, s->first) ||
          index > (UINT64)fs->clusters + 2ULL - s->first) return -1;
      s->cluster = s->first + (UINT32)index;
      s->index = index;
      return 1;
    }
    if (index - s->index >= fs->clusters + 2ULL - s->cluster) return -1;
    s->cluster += (UINT32)(index - s->index);
    s->index = index;
    return 1;
  }
  if (index < s->index) {
    /* Write paths read a later secondary entry and then patch an earlier
     * one from the same stream; restart at the head instead of adding a
     * negative offset to the current cluster. */
    s->cluster = s->first;
    s->anchor = s->first;
    s->distance = 0;
    s->interval = 1;
    s->index = 0;
  }
  while (s->index < index) {
    UINT64 fat_off = (UINT64)s->cluster * 4u;
    UINT32 next;

    if (stream_cache(s, fs->fat + fat_off / fs->sector_bytes) != 0) return -1;
    next = le32(s->data + fat_off % fs->sector_bytes);
    if (next == EXFAT_EOC) return 0;
    if (s->index + 1u >= fs->clusters || !valid_cluster(fs, next) ||
        next == s->anchor) return -1;
    if (++s->distance == s->interval) {
      s->anchor = next;
      s->distance = 0;
      if (s->interval <= fs->clusters / 2u) s->interval *= 2u;
    }
    s->cluster = next;
    s->index++;
  }
  return 1;
}

static int stream_read(stream_t *s, UINT64 off, UINT8 *out, UINT32 len) {
  exfat_fs_t *fs = s->fs;
  UINT64 sector = off / fs->sector_bytes;
  UINT32 in_sector = (UINT32)(off % fs->sector_bytes);
  int rc = stream_seek(s, sector / fs->cluster_sectors);

  if (rc <= 0) return rc;
  if (len > fs->sector_bytes - in_sector ||
      stream_cache(s, cluster_sector(fs, s->cluster) +
                   sector % fs->cluster_sectors) != 0) return -1;
  memcpy(out, s->data + in_sector, len);
  return 1;
}

/* Read-modify-write arbitrary bytes inside a mapped cluster stream. Used by
 * the write path for directory entries, the allocation bitmap and file data. */
static int stream_write(stream_t *s, UINT64 off, const void *buf, UINT32 len) {
  exfat_fs_t *fs = s->fs;
  const UINT8 *src = (const UINT8 *)buf;
  UINT32 done = 0u;

  while (done < len) {
    UINT64 at = off + done;
    UINT64 sector = at / fs->sector_bytes;
    UINT32 in_sector = (UINT32)(at % fs->sector_bytes);
    UINT64 phys;
    UINT32 chunk = fs->sector_bytes - in_sector;
    int rc = stream_seek(s, sector / fs->cluster_sectors);

    if (rc <= 0) return -1;
    if (chunk > len - done) chunk = len - done;
    phys = cluster_sector(fs, s->cluster) + sector % fs->cluster_sectors;
    if (stream_cache(s, phys) != 0) return -1;
    memcpy(s->data + in_sector, src + done, chunk);
    if (blkdev_write(fs->dev, fs->start + phys * fs->spb, fs->spb,
                     s->data) != 0) return -1;
    done += chunk;
  }
  return 0;
}

/* ---- the volume's up-case table -----------------------------------------
 * exFAT names are case-insensitive through a table the volume carries in its
 * root directory as entry type 0x82: a run-length compressed list of UTF-16
 * mappings, where 0xFFFF starts a run of units that map to themselves and
 * every other value maps the next unit. Folding ASCII bytes only made every
 * non-ASCII case pair unreachable through lookup - "Caf\"e.txt" could not be
 * opened as "CAF\'E.TXT", nor a Greek or Cyrillic name typed in the other
 * case - on a volume whose contents are otherwise readable. The table is
 * checksummed, so a torn copy is ignored instead of silently folding wrong. */

static int up_byte(stream_t *s, UINT64 off, UINT32 *sum, UINT8 *out) {
  if (stream_read(s, off, out, 1u) != 1) return -1;
  *sum = ((*sum >> 1) | (*sum << 31)) + *out;
  return 0;
}

static int up_unit(stream_t *s, UINT64 off, UINT32 *sum, UINT16 *out) {
  UINT8 b[2];

  if (up_byte(s, off, sum, &b[0]) != 0 ||
      up_byte(s, off + 1u, sum, &b[1]) != 0) return -1;
  *out = le16(b);
  return 0;
}

static int upcase_read(exfat_fs_t *fs, UINT32 root) {
  exfat_node_t dir = {0};
  stream_t scan, table;
  UINT8 entry[32];

  dir.first = root;
  dir.size = EXFAT_DIR_LIMIT;
  stream_init(&scan, fs, &dir);
  for (UINT64 off = 0; off + sizeof(entry) <= EXFAT_DIR_LIMIT; off += 32u) {
    UINT32 first, units, cluster;
    UINT64 data, at;
    UINT32 idx, end, sum = 0;

    if (stream_read(&scan, off, entry, sizeof(entry)) != 1) return -1;
    if (entry[0] == 0u) return -1; /* end of the root directory: no table */
    if (entry[0] != 0x82u) continue;
    if (entry[1] != 0u) continue; /* a table entry carries no secondaries */
    first = le32(entry + 8);
    units = le32(entry + 12);
    cluster = le32(entry + 20);
    data = le64(entry + 24);
    if (units == 0u || (UINT64)first + units > 0x10000ULL || data < 2u ||
        data > EXFAT_UPCASE_BYTES || !valid_cluster(fs, cluster)) return -1;
    memset(&table, 0, sizeof(table));
    table.fs = fs;
    table.first = table.cluster = table.anchor = cluster;
    table.interval = 1u;
    table.cached = ~0ULL;
    idx = first;
    end = first + units;
    at = 0;
    while (idx < end) {
      UINT16 v, skip;

      if (up_unit(&table, at, &sum, &v) != 0) return -1;
      at += 2u;
      if (v == 0xFFFFu) {
        if (up_unit(&table, at, &sum, &skip) != 0) return -1;
        at += 2u;
        if (skip > end - idx) return -1;
        idx += skip;
        continue;
      }
      if (at > data) return -1;
      if (v != (UINT16)idx) {
        if (fs->up_count == EXFAT_UPCASE_MAX) return -1;
        fs->up_from[fs->up_count] = (UINT16)idx;
        fs->up_to[fs->up_count] = v;
        fs->up_count++;
      }
      idx++;
    }
    if (sum != le32(entry + 4)) return -1;
    return at == data ? 0 : -1;
  }
  return -1;
}

/* Folding is all-or-nothing: either the volume's own table applies to every
 * name on it, or (no table, torn table, table too large) names fold the way
 * they did before - ASCII only. Half a table would make two names that the
 * volume considers equal compare unequal and vice versa. */
static void upcase_load(exfat_fs_t *fs, UINT32 root) {
  fs->up_count = 0;
  fs->up_ok = 0;
  if (upcase_read(fs, root) != 0) fs->up_count = 0;
  else fs->up_ok = 1;
}

static int append_utf8(char *out, UINT32 *len, UINT32 c) {
  UINT32 bytes = c < 0x80u ? 1u : c < 0x800u ? 2u : c < 0x10000u ? 3u : 4u;

  if (*len + bytes > VFS_NAME_MAX || c < 32u || c == '/' || c == '\\')
    return -1;
  if (bytes == 1u) {
    out[(*len)++] = (char)c;
    return 0;
  }
  out[(*len)++] = (char)((0xF00u >> bytes) | (c >> ((bytes - 1u) * 6u)));
  for (UINT32 i = bytes - 1u; i > 0u; i--)
    out[(*len)++] = (char)(0x80u | ((c >> ((i - 1u) * 6u)) & 63u));
  return 0;
}

static int decode_name(char *out, const UINT16 *name, UINT32 units) {
  UINT32 len = 0;
  for (UINT32 i = 0; i < units; i++) {
    UINT32 c = name[i];

    if (c >= 0xd800u && c <= 0xdbffu) {
      if (++i == units || name[i] < 0xdc00u || name[i] > 0xdfffu) return -1;
      c = 0x10000u + ((c - 0xd800u) << 10) + (name[i] - 0xdc00u);
    } else if (c >= 0xdc00u && c <= 0xdfffu) {
      return -1;
    }
    if (append_utf8(out, &len, c) != 0) return -1;
  }
  out[len] = 0;
  return 0;
}

static UINT16 entry_checksum(UINT16 sum, const UINT8 *entry, UINT32 skip) {
  for (UINT32 i = 0; i < 32u; i++) {
    if (skip && (i == 2u || i == 3u)) continue;
    sum = (UINT16)(((sum >> 1) | ((UINT32)sum << 15)) + entry[i]);
  }
  return sum;
}

/* Cursor already points past the file primary. The bounded set may span
 * sectors or clusters. Return 1 for a usable entry, 0 to skip it. */
static int read_set(stream_t *s, const UINT8 *primary, UINT64 *off,
                    UINT64 limit, exfat_node_t *node, UINT32 parent,
                    UINT64 entry_off) {
  UINT8 entry[32];
  UINT16 name[255];
  UINT32 count = primary[1];
  UINT32 units = 0, needed = 0, copied = 0;
  UINT16 sum = entry_checksum(0, primary, 1);
  int valid = count >= 2u;

  if (count * 32u > limit - *off) return -1;
  for (UINT32 i = 0; i < count; i++, *off += 32u) {
    if (stream_read(s, *off, entry, sizeof(entry)) != 1 || entry[0] == 0u)
      return -1;
    sum = entry_checksum(sum, entry, 0);
    if (i == 0u) {
      valid &= entry[0] == 0xc0u && entry[3] != 0u && (entry[1] & 1u) != 0u;
      units = entry[3];
      needed = (units + 14u) / 15u;
      node->contiguous = (entry[1] & 2u) != 0u;
      node->valid = le64(entry + 8);
      node->first = le32(entry + 20);
      node->size = le64(entry + 24);
      node->name_len = (UINT8)(units > 255u ? 255u : units);
    } else if (i <= needed) {
      valid &= entry[0] == 0xc1u;
      for (UINT32 j = 0; j < 15u && copied < units; j++)
        name[copied++] = le16(entry + 2u + j * 2u);
    } else {
      valid &= (entry[0] & 0xe0u) == 0xe0u; /* benign secondary */
    }
  }
  if (!valid || copied != units || sum != le16(primary + 2) ||
      decode_name(node->name, name, units) != 0) return 0;
  node->parent = parent;
  node->entry_off = entry_off;
  node->set_count = (UINT8)(count + 1u);
  node->used = 1u;
  node->directory = (le16(primary + 4) & 0x10u) != 0u;
  if (node->valid > node->size || (node->directory &&
      (node->valid != node->size))) return 0;
  if (node->size == 0u) return node->first == 0u;
  if (!valid_cluster(s->fs, node->first)) return 0;
  UINT64 cluster_bytes = (UINT64)s->fs->cluster_sectors * s->fs->sector_bytes;
  UINT64 max_clusters = node->contiguous ?
      s->fs->clusters + 2ULL - node->first : s->fs->clusters;
  return node->size <= max_clusters * cluster_bytes;
}

/* The node table is one heap block that doubles when it fills. `used` entries
 * are live and an inode number is an index into the table, so a grow copies
 * the live part into the larger block and every number keeps pointing at the
 * same entry. */
static int nodes_reserve(exfat_fs_t *fs, UINT32 need) {
  UINT32       cap;
  exfat_node_t *grow;

  if (need <= fs->node_cap) return 0;
  if (need > EXFAT_NODES_MAX) return -1;
  cap = fs->node_cap != 0u ? fs->node_cap : EXFAT_NODES_INIT;
  while (cap < need && cap < EXFAT_NODES_MAX) cap *= 2u;
  if (cap < need) cap = EXFAT_NODES_MAX;
  grow = kmalloc((UINT64)cap * sizeof(*grow));
  if (grow == NULL) return -1;
  if (fs->nodes != NULL) {
    memcpy(grow, fs->nodes, (UINTN)fs->used * sizeof(*grow));
    kfree(fs->nodes);
  }
  fs->nodes = grow;
  fs->node_cap = cap;
  return 0;
}

/* The table or the scan window ran out. Refuse the directory as a whole and
 * say so once in a while: listing the part that fits and returning success is
 * the shape that makes `ls` and `cp -r` drop entries silently, which is what
 * the FAT reader did before it was fixed the same way. */
static int scan_refused(exfat_fs_t *fs, UINT32 saved, const char *why) {
  static UINT32 reported;

  if (reported < 8u) {
    reported++;
    kputs(why);
  }
  fs->used = saved;
  return -1;
}

static int scan_dir(exfat_fs_t *fs, UINT32 ino) {
  if (ino == 0u || ino > fs->used || !fs->nodes[ino - 1u].directory) return -1;
  UINT64 size = fs->nodes[ino - 1u].size;
  UINT64 limit = size;
  UINT32 saved = fs->used;
  UINT64 off;
  int clipped;
  stream_t stream;
  UINT8 entry[32];

  if (fs->nodes[ino - 1u].scanned) return 0;
  /* The root directory has no recorded size (its chain carries none), so it
   * gets the window like any oversized directory. The window bounds the work
   * one listing may do, not what the volume holds: entries that continue past
   * it are refused below, so a window can never become a short listing that
   * claims to be complete. */
  if (ino == EXFAT_ROOT || limit > EXFAT_DIR_LIMIT) limit = EXFAT_DIR_LIMIT;
  clipped = limit != size;
  stream_init(&stream, fs, &fs->nodes[ino - 1u]);
  for (off = 0; off + sizeof(entry) <= limit;) {
    int rc = stream_read(&stream, off, entry, sizeof(entry));

    if (rc < 0 || (rc == 0 && ino != EXFAT_ROOT)) goto error;
    if (rc == 0 || entry[0] == 0u) break;
    {
      UINT64 entry_off = off;

      off += sizeof(entry);
      if (entry[0] == 0x85u) {
        exfat_node_t node = {0};

        rc = read_set(&stream, entry, &off, limit, &node, ino, entry_off);
        if (rc < 0) goto error;
        if (rc != 0) {
          if (nodes_reserve(fs, fs->used + 1u) != 0)
            return scan_refused(fs, saved,
                                "[EXFAT] node table full; directory listing refused\n");
          fs->nodes[fs->used++] = node;
        }
      }
    }
  }
  if (clipped && off + sizeof(entry) > limit)
    return scan_refused(fs, saved,
                        "[EXFAT] directory past the scan window; listing refused\n");
  /* nodes_reserve() grows the table by copying it into a new block and
   * freeing the old one. A `dir` pointer taken before the loop - and before
   * any entry was appended - dangles after the first grow: writing the flag
   * through it scribbled on freed memory and left the real node unscanned,
   * so the directory was walked (and its entries appended) all over again.
   * The inode number is the index into the table that survives the move. */
  fs->nodes[ino - 1u].scanned = 1;
  return 0;

error:
  fs->used = saved;
  return -1;
}

/* One code point of a UTF-8 string; a malformed byte stands for itself so a
 * name that is not valid UTF-8 can only ever match the same bad bytes. */
static UINT32 utf8_step(const UINT8 **p) {
  static const UINT32 mask[4] = {0x7Fu, 0x1Fu, 0x0Fu, 0x07u};
  const UINT8 *s = *p;
  UINT32 need, i, v;

  if (s[0] < 0x80u) {
    *p = s + 1;
    return s[0];
  }
  need = s[0] >= 0xF0u ? 3u : s[0] >= 0xE0u ? 2u : s[0] >= 0xC0u ? 1u : 0u;
  for (i = 1; i <= need; i++)
    if ((s[i] & 0xC0u) != 0x80u) break;
  if (need == 0u || i <= need) {
    *p = s + 1;
    return s[0];
  }
  v = s[0] & mask[need];
  for (i = 1; i <= need; i++) v = (v << 6) | (s[i] & 0x3Fu);
  *p = s + 1 + need;
  return v;
}

static UINT32 fold(exfat_fs_t *fs, UINT32 c) {
  UINT32 lo = 0, hi = fs->up_count;

  if (!fs->up_ok || c >= 0x10000u)
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
  while (lo < hi) {
    UINT32 mid = (lo + hi) / 2u;

    if (fs->up_from[mid] < c) lo = mid + 1u;
    else hi = mid;
  }
  return lo < fs->up_count && fs->up_from[lo] == c ? fs->up_to[lo] : c;
}

static int equal_name(exfat_fs_t *fs, const char *a, const char *b) {
  const UINT8 *pa = (const UINT8 *)a, *pb = (const UINT8 *)b;

  for (;;) {
    UINT32 ca = *pa != 0u ? utf8_step(&pa) : 0u;
    UINT32 cb = *pb != 0u ? utf8_step(&pb) : 0u;

    if (ca == 0u || cb == 0u) return ca == cb;
    if (fold(fs, ca) != fold(fs, cb)) return 0;
  }
}

static UINT32 lookup(vfs_fs_t *view, UINT32 dir, const char *name) {
  exfat_fs_t *fs = view->ctx;
  if (scan_dir(fs, dir) != 0) return 0;
  for (UINT32 i = 1; i < fs->used; i++)
    if (fs->nodes[i].used && fs->nodes[i].parent == dir &&
        equal_name(fs, fs->nodes[i].name, name))
      return i + 1u;
  return 0;
}

static int readdir(vfs_fs_t *view, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  exfat_fs_t *fs = view->ctx;
  if (scan_dir(fs, dir) != 0) return -1;
  for (UINT32 i = 1; i < fs->used; i++)
    if (fs->nodes[i].used && fs->nodes[i].parent == dir)
      cb(arg, i + 1u, fs->nodes[i].name);
  return 0;
}

static int stat(vfs_fs_t *view, UINT32 ino, UINT64 *size, UINT16 *mode) {
  exfat_fs_t *fs = view->ctx;
  if (ino == 0u || ino > fs->used) return -1;
  exfat_node_t *node = &fs->nodes[ino - 1u];
  if (!node->used) return -1;
  if (size != NULL) *size = node->size;
  if (mode != NULL) *mode = node->directory ? VFS_MODE_DIR : VFS_MODE_FILE;
  return 0;
}

static INT64 read_file(vfs_fs_t *view, UINT32 ino, UINT64 off, void *buf,
                       UINT32 len) {
  exfat_fs_t *fs = view->ctx;
  if (ino == 0u || ino > fs->used || !fs->nodes[ino - 1u].used ||
      fs->nodes[ino - 1u].directory) return -1;
  const exfat_node_t *node = &fs->nodes[ino - 1u];
  UINT8 *out = buf;
  UINT32 done = 0;
  stream_t stream;

  if (off >= node->size) return 0;
  if (len > node->size - off) len = (UINT32)(node->size - off);
  stream_init(&stream, fs, node);
  while (done < len && off < node->valid) {
    UINT32 chunk = fs->sector_bytes - (UINT32)(off % fs->sector_bytes);
    if (chunk > len - done) chunk = len - done;
    if (chunk > node->valid - off) chunk = (UINT32)(node->valid - off);
    if (stream_read(&stream, off, out + done, chunk) != 1) return -1;
    done += chunk;
    off += chunk;
  }
  if (done < len) memset(out + done, 0, len - done);
  return len;
}

static int sync_ro(vfs_fs_t *view) { (void)view; return 0; }

/* Free/total bytes on the volume.
 *
 * `SYS_STATFS` -> `vfs_space_path()` -> `vfs_fs_t::statfs` is how `df`, the
 * file manager's status line and any "is there room" check ask. exFAT has no
 * free-cluster counter either: the root directory carries an allocation bitmap
 * (entry type 0x81, one bit per cluster, 1 = in use) and that is the only
 * record of what is free. Missing this hook meant every exFAT volume answered
 * "unknown" while the same volume on Windows answers at once.
 *
 * The bitmap is usually marked "no FAT chain" (contiguous), but the entry's
 * flags decide that, not an assumption; either way the stream reader handles
 * it. Only the first `clusters` bits belong to the volume - the rest of the
 * last byte is padding. A bitmap that cannot be found or read returns -1:
 * "unknown" must not be reported as "0 free".
 */
static int statfs_fs(vfs_fs_t *view, UINT64 *total, UINT64 *freeb,
                     const char **fstype) {
  exfat_fs_t *fs = view->ctx;
  exfat_node_t dir = {0};
  exfat_node_t bits = {0};
  stream_t scan;
  stream_t bitmap;
  UINT8 entry[32];
  UINT8 buf[BLKDEV_BLOCK_MAX];
  UINT32 first = 0u;
  UINT64 bytes = 0u;
  UINT64 done = 0u;
  UINT64 free_clus = 0u;
  int found = 0;

  if (fs == NULL || fs->clusters == 0u || fs->nodes == NULL ||
      fs->used == 0u) {
    return -1;
  }
  dir.first = fs->nodes[0].first;
  dir.size = EXFAT_DIR_LIMIT;
  stream_init(&scan, fs, &dir);
  for (UINT64 off = 0; off + sizeof(entry) <= EXFAT_DIR_LIMIT; off += 32u) {
    if (stream_read(&scan, off, entry, sizeof(entry)) != 1) {
      return -1;
    }
    if (entry[0] == 0u) break; /* end of the root directory */
    if (entry[0] != 0x81u) continue;
    first = le32(entry + 20);
    bytes = le64(entry + 24);
    if (!valid_cluster(fs, first) ||
        bytes < ((UINT64)fs->clusters + 7u) / 8u) {
      return -1;
    }
    found = 1;
    break;
  }
  if (!found) {
    return -1;
  }
  bits.first = first;
  bits.size = bytes;
  bits.valid = bytes;
  /* The allocation bitmap is contiguous by definition (it has no stream
   * extension entry and no FAT chain); entry[1] only numbers it when a volume
   * has one bitmap per FAT. */
  bits.contiguous = 1u;
  stream_init(&bitmap, fs, &bits);

  while (done < fs->clusters) {
    UINT32 want = fs->sector_bytes;
    UINT32 lim;
    UINT32 i;

    if ((UINT64)want > ((UINT64)fs->clusters - done + 7u) / 8u) {
      want = (UINT32)(((UINT64)fs->clusters - done + 7u) / 8u);
    }
    if (want > sizeof(buf)) {
      want = (UINT32)sizeof(buf);
    }
    if (stream_read(&bitmap, done / 8u, buf, want) != 1) {
      return -1;
    }
    lim = want * 8u;
    if ((UINT64)lim > fs->clusters - done) {
      lim = (UINT32)(fs->clusters - done);
    }
    for (i = 0u; i < lim; i++) {
      if (((buf[i / 8u] >> (i % 8u)) & 1u) == 0u) free_clus++;
    }
    done += lim;
  }
  if (total != NULL) {
    *total = (UINT64)fs->clusters * (UINT64)fs->cluster_sectors *
             (UINT64)fs->sector_bytes;
  }
  if (freeb != NULL) {
    *freeb = free_clus * (UINT64)fs->cluster_sectors * (UINT64)fs->sector_bytes;
  }
  if (fstype != NULL) {
    *fstype = "exfat";
  }
  return 0;
}

static void bitmap_load(exfat_fs_t *fs, UINT32 root);
static INT64 exfat_write_file(vfs_fs_t *view, UINT32 ino, UINT64 off,
                              const void *buf, UINT32 len);
static int exfat_zero_file(vfs_fs_t *view, UINT32 ino);
static UINT32 exfat_make_file(vfs_fs_t *view, UINT32 dir, const char *name);
static UINT32 exfat_make_dir(vfs_fs_t *view, UINT32 dir, const char *name);
static int exfat_remove(vfs_fs_t *view, UINT32 dir, const char *name);
static int exfat_move(vfs_fs_t *view, UINT32 od, const char *on,
                      UINT32 nd, const char *nn);
static int exfat_sync_rw(vfs_fs_t *view);

int exfat_mount(vfs_fs_t *view, exfat_fs_t *fs, blkdev_t *dev) {
  UINT8 boot[BLKDEV_BLOCK_MAX];
  UINT64 start, count;
  UINT32 spb = blkdev_sectors_per_block(dev);

  if (find_volume(dev, &start, &count) != 0 ||
      blkdev_read(dev, start, spb, boot) != 0 ||
      boot[0] != 0xebu || boot[1] != 0x76u || boot[2] != 0x90u ||
      le16(boot + 510) != 0xaa55u || boot[105] != 1u ||
      boot[108] < 9u || boot[108] > 12u || boot[109] > 25u - boot[108] ||
      (boot[110] != 1u && boot[110] != 2u)) return -1;
  for (UINT32 i = 11; i < 64u; i++)
    if (boot[i] != 0u) return -1;

  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->start = start;
  fs->sector_bytes = 1u << boot[108];
  fs->spb = fs->sector_bytes / 512u;
  fs->sectors = le64(boot + 72);
  fs->fat_all = le32(boot + 80);
  fs->fat = fs->fat_all;
  UINT32 fat_len = le32(boot + 84);
  fs->fat_len = fat_len;
  fs->fat_count = boot[110];
  fs->heap = le32(boot + 88);
  fs->clusters = le32(boot + 92);
  UINT32 root = le32(boot + 96);
  fs->cluster_sectors = 1u << boot[109];

  if (fs->spb < spb || fs->spb % spb != 0u || fs->sectors < 24u ||
      fs->sectors > count / fs->spb || fs->fat < 24u ||
      fs->heap >= fs->sectors ||
      (UINT64)fs->fat_all + (UINT64)fat_len * boot[110] > fs->heap ||
      (UINT64)fat_len * fs->sector_bytes < (fs->clusters + 2ULL) * 4u ||
      fs->clusters > 0xfffffff5u || !valid_cluster(fs, root) ||
      (UINT64)fs->clusters * fs->cluster_sectors > fs->sectors - fs->heap)
    return -1;
  if (boot[110] == 2u && (boot[106] & 1u)) fs->fat += fat_len;
  if (check_boot(fs, boot) != 0) return -1;

  if (nodes_reserve(fs, 1u) != 0) return -1;
  memset(fs->nodes, 0, sizeof(fs->nodes[0]));
  fs->used = 1;
  fs->nodes[0].first = root;
  fs->nodes[0].directory = 1;
  fs->nodes[0].used = 1;
  upcase_load(fs, root);
  bitmap_load(fs, root);
  fs->writable = ((dev->flags & BLKDEV_FLAG_READONLY) == 0u &&
                  fs->bitmap_ok != 0u) ? 1u : 0u;
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_EXFAT;
  view->ctx = fs;
  view->root = EXFAT_ROOT;
  view->persistent = fs->writable ? 1 : 0;
  view->readonly = fs->writable ? 0 : 1;
  view->lookup = lookup;
  view->readdir = readdir;
  view->stat = stat;
  view->read = read_file;
  view->creat = exfat_make_file;
  view->mkdir = exfat_make_dir;
  view->unlink = exfat_remove;
  view->write = exfat_write_file;
  view->trunc = exfat_zero_file;
  view->rename = exfat_move;
  view->sync = fs->writable ? exfat_sync_rw : sync_ro;
  view->statfs = statfs_fs;
  return 0;
}

void exfat_unmount(exfat_fs_t *fs) {
  if (fs->nodes != NULL) kfree(fs->nodes);
  memset(fs, 0, sizeof(*fs));
}

/* ------------------------------------------------------------------ */
/* Writable exFAT path                                                 */
/* ------------------------------------------------------------------ */

static void w16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void w32(UINT8 *p, UINT32 v) {
  w16(p, v);
  w16(p + 2, v >> 16);
}

static void w64(UINT8 *p, UINT64 v) {
  w32(p, (UINT32)v);
  w32(p + 4, (UINT32)(v >> 32));
}

static int exfat_writable(exfat_fs_t *fs) {
  return (fs != NULL && fs->writable != 0u && fs->dev != NULL) ? 1 : 0;
}

static int write_sector(exfat_fs_t *fs, UINT64 sector, const UINT8 *data) {
  if (sector >= fs->sectors) return -1;
  return blkdev_write(fs->dev, fs->start + sector * fs->spb, fs->spb, data);
}

static UINT64 exfat_cluster_bytes(exfat_fs_t *fs) {
  return (UINT64)fs->cluster_sectors * fs->sector_bytes;
}

static int exfat_eoc(UINT32 v) {
  return v >= 0xFFFFFFF7u;
}

static void bitmap_load(exfat_fs_t *fs, UINT32 root) {
  exfat_node_t dir = {0};
  stream_t scan;
  UINT8 entry[32];

  fs->bitmap_ok = 0u;
  dir.first = root;
  dir.size = EXFAT_DIR_LIMIT;
  stream_init(&scan, fs, &dir);
  for (UINT64 off = 0; off + sizeof(entry) <= EXFAT_DIR_LIMIT; off += 32u) {
    if (stream_read(&scan, off, entry, sizeof(entry)) != 1) return;
    if (entry[0] == 0u) return;
    if (entry[0] != 0x81u) continue;
    {
      UINT32 first = le32(entry + 20);
      UINT64 bytes = le64(entry + 24);

      if (!valid_cluster(fs, first) ||
          bytes < ((UINT64)fs->clusters + 7u) / 8u) return;
      fs->bitmap_cluster = first;
      fs->bitmap_len = bytes;
      fs->bitmap_ok = 1u;
      return;
    }
  }
}

static void bitmap_stream(exfat_fs_t *fs, stream_t *s) {
  exfat_node_t bits = {0};

  bits.first = fs->bitmap_cluster;
  bits.size = fs->bitmap_len;
  bits.valid = fs->bitmap_len;
  bits.contiguous = 1u;
  stream_init(s, fs, &bits);
}

static int bitmap_get(exfat_fs_t *fs, UINT32 cluster, int *used) {
  stream_t s;
  UINT8 b = 0u;
  UINT64 bit;

  if (fs->bitmap_ok == 0u || !valid_cluster(fs, cluster)) return -1;
  bit = (UINT64)(cluster - 2u);
  bitmap_stream(fs, &s);
  if (stream_read(&s, bit / 8u, &b, 1u) != 1) return -1;
  *used = (b >> (bit % 8u)) & 1u;
  return 0;
}

static int bitmap_set(exfat_fs_t *fs, UINT32 cluster, int used) {
  stream_t s;
  UINT8 b = 0u;
  UINT64 bit;

  if (fs->bitmap_ok == 0u || !valid_cluster(fs, cluster)) return -1;
  bit = (UINT64)(cluster - 2u);
  bitmap_stream(fs, &s);
  if (stream_read(&s, bit / 8u, &b, 1u) != 1) return -1;
  if (used) b = (UINT8)(b | (UINT8)(1u << (bit % 8u)));
  else b = (UINT8)(b & ~(UINT8)(1u << (bit % 8u)));
  return stream_write(&s, bit / 8u, &b, 1u);
}

static int fat_get(exfat_fs_t *fs, UINT32 cluster, UINT32 *out) {
  UINT64 off;
  UINT64 sector;
  UINT8 buf[BLKDEV_BLOCK_MAX];

  if (!valid_cluster(fs, cluster)) return -1;
  off = (UINT64)cluster * 4u;
  if (off + 4u > (UINT64)fs->fat_len * fs->sector_bytes) return -1;
  sector = fs->fat + off / fs->sector_bytes;
  if (read_sector(fs, sector, buf) != 0) return -1;
  *out = le32(buf + off % fs->sector_bytes);
  return 0;
}

static int fat_set(exfat_fs_t *fs, UINT32 cluster, UINT32 value) {
  UINT64 off;
  UINT32 copy;

  if (!valid_cluster(fs, cluster)) return -1;
  off = (UINT64)cluster * 4u;
  if (off + 4u > (UINT64)fs->fat_len * fs->sector_bytes) return -1;
  for (copy = 0u; copy < fs->fat_count; copy++) {
    UINT64 base = (UINT64)fs->fat_all + (UINT64)copy * fs->fat_len;
    UINT64 sector = base + off / fs->sector_bytes;
    UINT8 buf[BLKDEV_BLOCK_MAX];

    if (read_sector(fs, sector, buf) != 0) return -1;
    w32(buf + off % fs->sector_bytes, value);
    if (write_sector(fs, sector, buf) != 0) return -1;
  }
  return 0;
}

static int exfat_alloc_cluster(exfat_fs_t *fs, UINT32 *out) {
  for (UINT32 c = 2u; c - 2u < fs->clusters; c++) {
    int used = 0;

    if (bitmap_get(fs, c, &used) != 0) return -1;
    if (used) continue;
    if (bitmap_set(fs, c, 1) != 0) return -1;
    if (fat_set(fs, c, EXFAT_EOC) != 0) {
      (VOID)bitmap_set(fs, c, 0);
      return -1;
    }
    *out = c;
    return 0;
  }
  return -1;
}

static int exfat_chain_info(exfat_fs_t *fs, const exfat_node_t *node,
                            UINT32 *count, UINT32 *last) {
  UINT32 n = 0u, l = 0u;
  UINT32 c = node->first;

  if (count != NULL) *count = 0u;
  if (last != NULL) *last = 0u;
  if (c == 0u) return 0;
  if (!valid_cluster(fs, c)) return -1;
  if (node->contiguous) {
    UINT64 cb = exfat_cluster_bytes(fs);
    UINT64 cnt = (node->size + cb - 1u) / cb;

    if (node->size != 0u && cnt == 0u) cnt = 1u;
    if (cnt > fs->clusters || cnt > (UINT64)fs->clusters + 2u - c) return -1;
    if (count != NULL) *count = (UINT32)cnt;
    if (last != NULL) *last = (cnt != 0u) ? c + (UINT32)cnt - 1u : 0u;
    return 0;
  }
  for (UINT32 guard = 0u; guard <= fs->clusters; guard++) {
    UINT32 next = 0u;

    if (!valid_cluster(fs, c)) return -1;
    l = c;
    n++;
    if (fat_get(fs, c, &next) != 0) return -1;
    if (exfat_eoc(next)) break;
    if (!valid_cluster(fs, next) || next == c || next == node->first) return -1;
    c = next;
  }
  if (n > fs->clusters) return -1;
  if (count != NULL) *count = n;
  if (last != NULL) *last = l;
  return 0;
}

static int exfat_free_chain(exfat_fs_t *fs, UINT32 first, UINT8 contiguous,
                            UINT64 size) {
  if (first == 0u) return 0;
  if (!valid_cluster(fs, first)) return -1;
  if (contiguous) {
    UINT64 cb = exfat_cluster_bytes(fs);
    UINT64 cnt = (size + cb - 1u) / cb;

    if (size != 0u && cnt == 0u) cnt = 1u;
    if (cnt > fs->clusters) return -1;
    for (UINT32 i = 0u; i < (UINT32)cnt; i++) {
      UINT32 c = first + i;
      if (!valid_cluster(fs, c)) return -1;
      if (bitmap_set(fs, c, 0) != 0) return -1;
    }
    return 0;
  }
  {
    UINT32 c = first;
    for (UINT32 guard = 0u; guard <= fs->clusters; guard++) {
      UINT32 next = 0u;

      if (!valid_cluster(fs, c)) return -1;
      if (fat_get(fs, c, &next) != 0) return -1;
      if (bitmap_set(fs, c, 0) != 0) return -1;
      if (fat_set(fs, c, 0u) != 0) return -1;
      if (exfat_eoc(next) || next == c) return 0;
      c = next;
    }
  }
  return -1;
}

static int exfat_convert_chain(exfat_fs_t *fs, exfat_node_t *node) {
  UINT32 count = 0u, last = 0u;

  if (node->contiguous == 0u) return 0;
  if (exfat_chain_info(fs, node, &count, &last) != 0) return -1;
  if (count == 0u) {
    node->contiguous = 0u;
    return 0;
  }
  for (UINT32 i = 0u; i < count; i++) {
    UINT32 c = node->first + i;
    UINT32 v = (i + 1u < count) ? c + 1u : EXFAT_EOC;

    if (fat_set(fs, c, v) != 0) return -1;
  }
  node->contiguous = 0u;
  return 0;
}

static int exfat_free_new_chain(exfat_fs_t *fs, UINT32 first) {
  UINT32 c = first;

  for (UINT32 guard = 0u; guard <= fs->clusters; guard++) {
    UINT32 next = 0u;

    if (!valid_cluster(fs, c)) return -1;
    if (fat_get(fs, c, &next) != 0) return -1;
    (VOID)bitmap_set(fs, c, 0);
    (VOID)fat_set(fs, c, 0u);
    if (exfat_eoc(next) || next == c) return 0;
    c = next;
  }
  return -1;
}

static int exfat_extend_chain(exfat_fs_t *fs, exfat_node_t *node,
                              UINT32 need) {
  UINT32 old_count = 0u, old_last = 0u;
  UINT32 new_first = 0u, prev = 0u;

  if (node->first == 0u) {
    if (need == 0u) return 0;
  } else if (exfat_chain_info(fs, node, &old_count, &old_last) != 0) {
    return -1;
  }
  if (need <= old_count) return 0;
  if (node->contiguous != 0u && old_count != 0u) {
    if (exfat_convert_chain(fs, node) != 0) return -1;
  } else if (node->contiguous != 0u) {
    node->contiguous = 0u;
  }
  for (UINT32 i = old_count; i < need; i++) {
    UINT32 c = 0u;

    if (exfat_alloc_cluster(fs, &c) != 0) {
      if (new_first != 0u) (VOID)exfat_free_new_chain(fs, new_first);
      return -1;
    }
    if (prev != 0u) {
      if (fat_set(fs, prev, c) != 0) {
        if (new_first != 0u) (VOID)exfat_free_new_chain(fs, new_first);
        return -1;
      }
    } else {
      new_first = c;
    }
    prev = c;
  }
  if (new_first == 0u) return 0;
  if (old_count == 0u) {
    node->first = new_first;
  } else if (fat_set(fs, old_last, new_first) != 0) {
    (VOID)exfat_free_new_chain(fs, new_first);
    return -1;
  }
  node->contiguous = 0u;
  return 0;
}

static int dir_read_entry(exfat_fs_t *fs, UINT32 dir_ino, UINT64 off,
                          UINT8 e[32]) {
  exfat_node_t *dir;
  stream_t s;

  if (dir_ino == 0u || dir_ino > fs->used) return -1;
  dir = &fs->nodes[dir_ino - 1u];
  if (!dir->used || !dir->directory) return -1;
  stream_init(&s, fs, dir);
  return (stream_read(&s, off, e, 32u) == 1) ? 0 : -1;
}

static int dir_write_entry(exfat_fs_t *fs, UINT32 dir_ino, UINT64 off,
                           const UINT8 e[32]) {
  exfat_node_t *dir;
  stream_t s;

  if (dir_ino == 0u || dir_ino > fs->used) return -1;
  dir = &fs->nodes[dir_ino - 1u];
  if (!dir->used || !dir->directory) return -1;
  stream_init(&s, fs, dir);
  return stream_write(&s, off, e, 32u);
}

static int exfat_update_stream_entry(exfat_fs_t *fs, UINT32 ino) {
  exfat_node_t *node;
  exfat_node_t *parent;
  stream_t s;
  UINT8 prim[32], stream_e[32], entry[32];
  UINT16 sum;

  if (ino == EXFAT_ROOT || ino == 0u || ino > fs->used) return 0;
  node = &fs->nodes[ino - 1u];
  if (!node->used || node->parent == 0u) return 0;
  parent = &fs->nodes[node->parent - 1u];
  if (!parent->used || !parent->directory) return -1;
  stream_init(&s, fs, parent);
  if (stream_read(&s, node->entry_off, prim, 32u) != 1) return -1;
  if (node->set_count < 2u) return -1;
  if (stream_read(&s, node->entry_off + 32u, stream_e, 32u) != 1) return -1;
  stream_e[1] = (UINT8)(1u | (node->contiguous ? 2u : 0u));
  w64(stream_e + 8, node->valid);
  w32(stream_e + 20, node->first);
  w64(stream_e + 24, node->size);
  sum = entry_checksum(0, prim, 1);
  for (UINT32 i = 1u; i < node->set_count; i++) {
    if (i == 1u) {
      sum = entry_checksum(sum, stream_e, 0);
    } else {
      if (stream_read(&s, node->entry_off + (UINT64)i * 32u, entry, 32u) != 1)
        return -1;
      sum = entry_checksum(sum, entry, 0);
    }
  }
  if (stream_write(&s, node->entry_off + 32u, stream_e, 32u) != 0) return -1;
  w16(prim + 2, sum);
  return stream_write(&s, node->entry_off, prim, 32u);
}

static int dir_count_clusters(exfat_fs_t *fs, UINT32 dir_ino,
                              UINT32 *count, UINT32 *last) {
  if (dir_ino == 0u || dir_ino > fs->used) return -1;
  return exfat_chain_info(fs, &fs->nodes[dir_ino - 1u], count, last);
}

static int dir_extend(exfat_fs_t *fs, UINT32 dir_ino) {
  exfat_node_t *node;
  UINT32 count = 0u, last = 0u, fresh = 0u;
  UINT8 zero[BLKDEV_BLOCK_MAX];

  if (dir_ino == 0u || dir_ino > fs->used) return -1;
  node = &fs->nodes[dir_ino - 1u];
  if (!node->used || !node->directory) return -1;
  if (dir_count_clusters(fs, dir_ino, &count, &last) != 0 || last == 0u ||
      count == 0u) return -1;
  if (node->contiguous != 0u && dir_ino != EXFAT_ROOT) {
    if (exfat_convert_chain(fs, node) != 0) return -1;
    if (dir_count_clusters(fs, dir_ino, &count, &last) != 0) return -1;
  }
  if (exfat_alloc_cluster(fs, &fresh) != 0) return -1;
  if (fat_set(fs, last, fresh) != 0) {
    (VOID)exfat_free_new_chain(fs, fresh);
    return -1;
  }
  memset(zero, 0, sizeof(zero));
  for (UINT32 s = 0u; s < fs->cluster_sectors; s++) {
    if (write_sector(fs, cluster_sector(fs, fresh) + s, zero) != 0) {
      (VOID)exfat_free_new_chain(fs, fresh);
      return -1;
    }
  }
  if (dir_ino != EXFAT_ROOT) {
    UINT64 cb = exfat_cluster_bytes(fs);
    node->size += cb;
    node->valid = node->size;
    if (exfat_update_stream_entry(fs, dir_ino) != 0) return -1;
  }
  return 0;
}

static int dir_find_free(exfat_fs_t *fs, UINT32 dir_ino, UINT32 need,
                         UINT32 *slot_out, int *consumed_end) {
  for (UINT32 attempt = 0u; attempt <= fs->clusters; attempt++) {
    UINT32 count = 0u, last = 0u;
    UINT64 cb = exfat_cluster_bytes(fs);
    UINT32 per = (UINT32)(cb / 32u);
    UINT32 capacity, run = 0u, start = 0u, i;
    int had_zero = 0;

    if (dir_count_clusters(fs, dir_ino, &count, &last) != 0) return -1;
    capacity = count * per;
    for (i = 0u; i < capacity; i++) {
      UINT8 e[32];

      if (dir_read_entry(fs, dir_ino, (UINT64)i * 32u, e) != 0) return -1;
      if ((e[0] & 0x80u) == 0u) {
        if (run == 0u) {
          start = i;
          had_zero = 0;
        }
        if (e[0] == 0u) had_zero = 1;
        run++;
        if (run == need) {
          *slot_out = start;
          if (consumed_end != NULL) *consumed_end = had_zero;
          return 0;
        }
      } else {
        run = 0u;
        had_zero = 0;
      }
    }
    if (dir_extend(fs, dir_ino) != 0) return -1;
  }
  return -1;
}

static int exfat_utf8_units(const char *name, UINT16 *out, UINT32 max,
                            UINT32 *out_n) {
  const UINT8 *p = (const UINT8 *)name;
  UINT32 n = 0u;

  if (name == NULL || out == NULL || name[0] == '\0') return -1;
  if (name[0] == '.' && (name[1] == '\0' ||
      (name[1] == '.' && name[2] == '\0'))) return -1;
  while (*p != 0u) {
    UINT32 c, need;

    if (*p < 0x80u) {
      c = *p++;
      need = 0u;
    } else if ((*p & 0xE0u) == 0xC0u) {
      c = *p++ & 0x1Fu;
      need = 1u;
    } else if ((*p & 0xF0u) == 0xE0u) {
      c = *p++ & 0x0Fu;
      need = 2u;
    } else if ((*p & 0xF8u) == 0xF0u) {
      c = *p++ & 0x07u;
      need = 3u;
    } else {
      return -1;
    }
    for (UINT32 i = 0u; i < need; i++) {
      UINT8 b = *p++;

      if ((b & 0xC0u) != 0x80u) return -1;
      c = (c << 6) | (b & 0x3Fu);
    }
    if (c < 0x20u || c == 0x7Fu || c == '/' || c == '\\' || c == ':' ||
        c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
      return -1;
    if (c <= 0xFFFFu) {
      if (n >= max) return -1;
      out[n++] = (UINT16)c;
    } else if (c <= 0x10FFFFu) {
      UINT32 t = c - 0x10000u;
      if (n + 2u > max) return -1;
      out[n++] = (UINT16)(0xD800u + (t >> 10));
      out[n++] = (UINT16)(0xDC00u + (t & 0x3FFu));
    } else {
      return -1;
    }
  }
  if (n == 0u || n > 255u) return -1;
  if (out[n - 1u] == (UINT16)'.' || out[n - 1u] == (UINT16)' ') return -1;
  *out_n = n;
  return 0;
}

static UINT16 exfat_name_hash(exfat_fs_t *fs, const UINT16 *units,
                              UINT32 n) {
  UINT16 hash = 0u;

  for (UINT32 i = 0u; i < n; i++) {
    UINT16 u = (UINT16)fold(fs, units[i]);

    for (UINT32 k = 0u; k < 2u; k++) {
      UINT8 b = (k == 0u) ? (UINT8)(u & 0xFFu) : (UINT8)(u >> 8);
      hash = (UINT16)(((hash >> 1) | ((UINT32)hash << 15)) + b);
    }
  }
  return hash;
}

static int exfat_emit_set(exfat_fs_t *fs, UINT32 dir_ino,
                          const UINT16 *units, UINT32 nunits, UINT8 attr,
                          UINT32 first, UINT64 size, UINT64 valid,
                          UINT8 contiguous, UINT64 *entry_off_out,
                          UINT8 *set_count_out) {
  UINT8 ent[20u * 32u];
  UINT32 name_entries = (nunits + 14u) / 15u;
  UINT32 secondaries = 1u + name_entries;
  UINT32 total = 1u + secondaries;
  UINT32 slot = 0u;
  int consumed = 0;
  UINT16 sum;

  if (total > 20u) return -1;
  memset(ent, 0, sizeof(ent));
  ent[0] = 0x85u;
  ent[1] = (UINT8)secondaries;
  w16(ent + 2, 0u);
  w16(ent + 4, attr);
  ent[32] = 0xC0u;
  ent[32 + 1] = (UINT8)(1u | (contiguous ? 2u : 0u));
  ent[32 + 3] = (UINT8)nunits;
  w16(ent + 32 + 4, exfat_name_hash(fs, units, nunits));
  w64(ent + 32 + 8, valid);
  w32(ent + 32 + 20, first);
  w64(ent + 32 + 24, size);
  for (UINT32 j = 0u; j < name_entries; j++) {
    UINT8 *ne = ent + (2u + j) * 32u;

    ne[0] = 0xC1u;
    for (UINT32 k = 0u; k < 15u; k++) {
      UINT32 idx = j * 15u + k;
      UINT16 u = (idx < nunits) ? units[idx] : 0u;
      w16(ne + 2u + k * 2u, u);
    }
  }
  sum = entry_checksum(0, ent, 1);
  for (UINT32 i = 1u; i <= secondaries; i++)
    sum = entry_checksum(sum, ent + i * 32u, 0);
  w16(ent + 2, sum);
  if (dir_find_free(fs, dir_ino, total, &slot, &consumed) != 0) return -1;
  for (UINT32 i = 0u; i < total; i++) {
    if (dir_write_entry(fs, dir_ino, (UINT64)(slot + i) * 32u,
                        ent + i * 32u) != 0) return -1;
  }
  if (consumed != 0) {
    UINT32 count = 0u, last = 0u, capacity;
    UINT32 next = slot + total;

    if (dir_count_clusters(fs, dir_ino, &count, &last) != 0) return -1;
    capacity = count * (UINT32)(exfat_cluster_bytes(fs) / 32u);
    if (next < capacity) {
      UINT8 z[32];

      memset(z, 0, sizeof(z));
      if (dir_write_entry(fs, dir_ino, (UINT64)next * 32u, z) != 0)
        return -1;
    }
  }
  if (entry_off_out != NULL) *entry_off_out = (UINT64)slot * 32u;
  if (set_count_out != NULL) *set_count_out = (UINT8)total;
  return 0;
}

static UINT32 exfat_add_node(exfat_fs_t *fs, UINT32 parent, const char *name,
                             UINT8 directory, UINT32 first, UINT64 size,
                             UINT64 valid, UINT8 contiguous, UINT64 entry_off,
                             UINT8 set_count, UINT8 name_len, UINT8 scanned) {
  UINT32 idx;
  exfat_node_t *n;

  if (fs->used >= fs->node_cap) return 0u;
  idx = fs->used++;
  n = &fs->nodes[idx];
  memset(n, 0, sizeof(*n));
  n->used = 1u;
  n->parent = parent;
  n->directory = directory;
  n->first = first;
  n->size = size;
  n->valid = valid;
  n->contiguous = contiguous;
  n->entry_off = entry_off;
  n->set_count = set_count;
  n->name_len = name_len;
  n->scanned = scanned;
  {
    UINTN k = 0u;
    while (k < VFS_NAME_MAX && name[k] != '\0') {
      n->name[k] = name[k];
      k++;
    }
    n->name[k] = '\0';
  }
  return idx + 1u;
}

static UINT32 exfat_find_child(exfat_fs_t *fs, UINT32 dir, const char *name) {
  if (scan_dir(fs, dir) != 0) return 0u;
  for (UINT32 i = 1u; i < fs->used; i++) {
    if (fs->nodes[i].used && fs->nodes[i].parent == dir &&
        equal_name(fs, fs->nodes[i].name, name)) return i + 1u;
  }
  return 0u;
}

static int exfat_delete_node(exfat_fs_t *fs, UINT32 ino) {
  exfat_node_t *node;
  UINT32 parent;

  if (ino == 0u || ino == EXFAT_ROOT || ino > fs->used) return -1;
  node = &fs->nodes[ino - 1u];
  if (!node->used || node->parent == 0u || node->set_count == 0u)
    return -1;
  parent = node->parent;
  for (UINT32 i = 0u; i < node->set_count; i++) {
    UINT8 e[32];

    if (dir_read_entry(fs, parent, node->entry_off + (UINT64)i * 32u, e) != 0)
      return -1;
    e[0] = (UINT8)(e[0] & 0x7Fu);
    if (dir_write_entry(fs, parent, node->entry_off + (UINT64)i * 32u, e) != 0)
      return -1;
  }
  if (exfat_free_chain(fs, node->first, node->contiguous, node->size) != 0)
    return -1;
  node->used = 0u;
  while (fs->used > 1u && fs->nodes[fs->used - 1u].used == 0u) fs->used--;
  return 0;
}

static UINT32 exfat_make_file(vfs_fs_t *view, UINT32 dir, const char *name) {
  exfat_fs_t *fs = view->ctx;
  UINT16 units[256];
  UINT32 nunits = 0u;
  UINT64 entry_off = 0u;
  UINT8 set_count = 0u;

  if (!exfat_writable(fs) || name == NULL || dir == 0u || dir > fs->used)
    return 0u;
  if (!fs->nodes[dir - 1u].used || !fs->nodes[dir - 1u].directory) return 0u;
  if (scan_dir(fs, dir) != 0 || exfat_find_child(fs, dir, name) != 0u)
    return 0u;
  if (exfat_utf8_units(name, units, 255u, &nunits) != 0) return 0u;
  if (nodes_reserve(fs, fs->used + 1u) != 0) return 0u;
  if (exfat_emit_set(fs, dir, units, nunits, 0x20u, 0u, 0u, 0u, 0u,
                     &entry_off, &set_count) != 0) return 0u;
  return exfat_add_node(fs, dir, name, 0u, 0u, 0u, 0u, 0u, entry_off,
                        set_count, (UINT8)(nunits > 255u ? 255u : nunits), 0u);
}

static UINT32 exfat_make_dir(vfs_fs_t *view, UINT32 dir, const char *name) {
  exfat_fs_t *fs = view->ctx;
  UINT16 units[256];
  UINT32 nunits = 0u, fresh = 0u;
  UINT64 entry_off = 0u, cb;
  UINT8 set_count = 0u, zero[BLKDEV_BLOCK_MAX];

  if (!exfat_writable(fs) || name == NULL || dir == 0u || dir > fs->used)
    return 0u;
  if (!fs->nodes[dir - 1u].used || !fs->nodes[dir - 1u].directory) return 0u;
  if (scan_dir(fs, dir) != 0 || exfat_find_child(fs, dir, name) != 0u)
    return 0u;
  if (exfat_utf8_units(name, units, 255u, &nunits) != 0) return 0u;
  if (nodes_reserve(fs, fs->used + 1u) != 0) return 0u;
  if (exfat_alloc_cluster(fs, &fresh) != 0) return 0u;
  memset(zero, 0, sizeof(zero));
  for (UINT32 s = 0u; s < fs->cluster_sectors; s++) {
    if (write_sector(fs, cluster_sector(fs, fresh) + s, zero) != 0) {
      (VOID)exfat_free_chain(fs, fresh, 0u, 0u);
      return 0u;
    }
  }
  cb = exfat_cluster_bytes(fs);
  if (exfat_emit_set(fs, dir, units, nunits, 0x10u, fresh, cb, cb, 0u,
                     &entry_off, &set_count) != 0) {
    (VOID)exfat_free_chain(fs, fresh, 0u, 0u);
    return 0u;
  }
  return exfat_add_node(fs, dir, name, 1u, fresh, cb, cb, 0u, entry_off,
                        set_count, (UINT8)(nunits > 255u ? 255u : nunits), 1u);
}

static int exfat_remove(vfs_fs_t *view, UINT32 dir, const char *name) {
  exfat_fs_t *fs = view->ctx;
  UINT32 ino;

  if (!exfat_writable(fs) || name == NULL) return -1;
  ino = exfat_find_child(fs, dir, name);
  if (ino == 0u || ino == EXFAT_ROOT) return -1;
  if (fs->nodes[ino - 1u].directory != 0u) {
    if (scan_dir(fs, ino) != 0) return -1;
    for (UINT32 i = 1u; i < fs->used; i++) {
      if (fs->nodes[i].used && fs->nodes[i].parent == ino) return -1;
    }
  }
  return exfat_delete_node(fs, ino);
}

static int exfat_zero_file(vfs_fs_t *view, UINT32 ino) {
  exfat_fs_t *fs = view->ctx;
  exfat_node_t *node;

  if (!exfat_writable(fs) || ino == 0u || ino > fs->used) return -1;
  node = &fs->nodes[ino - 1u];
  if (!node->used || node->directory) return -1;
  if (exfat_free_chain(fs, node->first, node->contiguous, node->size) != 0)
    return -1;
  node->first = 0u;
  node->size = 0u;
  node->valid = 0u;
  node->contiguous = 0u;
  return exfat_update_stream_entry(fs, ino);
}

static INT64 exfat_write_file(vfs_fs_t *view, UINT32 ino, UINT64 off,
                              const void *buf, UINT32 len) {
  exfat_fs_t *fs = view->ctx;
  exfat_node_t *node;
  UINT64 cb, old_size, old_valid, new_end, new_size;
  UINT32 need_count;
  stream_t s;

  if (!exfat_writable(fs) || ino == 0u || ino > fs->used || buf == NULL)
    return -1;
  node = &fs->nodes[ino - 1u];
  if (!node->used || node->directory) return -1;
  if (len == 0u) return 0;
  if (off > ~0ULL - (UINT64)len) return -1;
  cb = exfat_cluster_bytes(fs);
  old_size = node->size;
  old_valid = node->valid;
  new_end = off + (UINT64)len;
  new_size = (new_end > old_size) ? new_end : old_size;
  need_count = (UINT32)((new_size + cb - 1u) / cb);
  if (new_size == 0u) need_count = 0u;
  if (exfat_extend_chain(fs, node, need_count) != 0) return -1;
  stream_init(&s, fs, node);
  if (off > old_valid) {
    UINT8 zero[BLKDEV_BLOCK_MAX];

    memset(zero, 0, sizeof(zero));
    for (UINT64 at = old_valid; at < off;) {
      UINT64 remain = off - at;
      UINT32 chunk = (remain < (UINT64)sizeof(zero)) ? (UINT32)remain
                                                      : (UINT32)sizeof(zero);
      if (stream_write(&s, at, zero, chunk) != 0) return -1;
      at += chunk;
    }
  }
  if (stream_write(&s, off, buf, len) != 0) return -1;
  node->size = new_size;
  if (new_end > node->valid) node->valid = new_end;
  if (exfat_update_stream_entry(fs, ino) != 0) return -1;
  return (INT64)len;
}

static int exfat_move(vfs_fs_t *view, UINT32 od, const char *on,
                      UINT32 nd, const char *nn) {
  exfat_fs_t *fs = view->ctx;
  UINT32 old_ino, target;
  UINT16 units[256];
  UINT32 nunits = 0u;
  UINT64 new_off = 0u;
  UINT8 new_set = 0u, attr;
  exfat_node_t *old;

  if (!exfat_writable(fs) || on == NULL || nn == NULL) return -1;
  if (od == 0u || nd == 0u || od > fs->used || nd > fs->used) return -1;
  if (!fs->nodes[od - 1u].used || !fs->nodes[od - 1u].directory ||
      !fs->nodes[nd - 1u].used || !fs->nodes[nd - 1u].directory) return -1;
  if (scan_dir(fs, od) != 0 || scan_dir(fs, nd) != 0) return -1;
  old_ino = exfat_find_child(fs, od, on);
  if (old_ino == 0u || old_ino == EXFAT_ROOT) return -1;
  if (od == nd && equal_name(fs, on, nn)) return 0;
  if (exfat_utf8_units(nn, units, 255u, &nunits) != 0) return -1;
  target = exfat_find_child(fs, nd, nn);
  if (target != 0u && target != old_ino) {
    if (target == EXFAT_ROOT) return -1;
    if (fs->nodes[target - 1u].directory != 0u) {
      if (scan_dir(fs, target) != 0) return -1;
      for (UINT32 i = 1u; i < fs->used; i++) {
        if (fs->nodes[i].used && fs->nodes[i].parent == target) return -1;
      }
    }
    if (exfat_delete_node(fs, target) != 0) return -1;
  }
  old = &fs->nodes[old_ino - 1u];
  attr = old->directory ? 0x10u : 0x20u;
  if (exfat_emit_set(fs, nd, units, nunits, attr, old->first, old->size,
                     old->valid, old->contiguous, &new_off, &new_set) != 0)
    return -1;
  old = &fs->nodes[old_ino - 1u];
  for (UINT32 i = 0u; i < old->set_count; i++) {
    UINT8 e[32];

    if (dir_read_entry(fs, od, old->entry_off + (UINT64)i * 32u, e) != 0)
      return -1;
    e[0] = (UINT8)(e[0] & 0x7Fu);
    if (dir_write_entry(fs, od, old->entry_off + (UINT64)i * 32u, e) != 0)
      return -1;
  }
  old->parent = nd;
  old->entry_off = new_off;
  old->set_count = new_set;
  old->name_len = (UINT8)(nunits > 255u ? 255u : nunits);
  {
    UINTN k = 0u;
    while (k < VFS_NAME_MAX && nn[k] != '\0') {
      old->name[k] = nn[k];
      k++;
    }
    old->name[k] = '\0';
  }
  return 0;
}

static int exfat_sync_rw(vfs_fs_t *view) {
  exfat_fs_t *fs = view->ctx;
  return (fs != NULL && fs->dev != NULL) ? blkdev_flush(fs->dev) : -1;
}
