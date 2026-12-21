/* Read-only exFAT 1.x, Microsoft specification sections 3, 4 and 7. */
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
  s->cluster = s->anchor = node->first;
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
    if (index - s->index >= fs->clusters + 2ULL - s->cluster) return -1;
    s->cluster += (UINT32)(index - s->index);
    s->index = index;
    return 1;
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
    table.cluster = table.anchor = cluster;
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
                    UINT64 limit, exfat_node_t *node) {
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
    off += sizeof(entry);
    if (entry[0] == 0x85u) {
      exfat_node_t node = {0};

      rc = read_set(&stream, entry, &off, limit, &node);
      if (rc < 0) goto error;
      if (rc != 0) {
        if (nodes_reserve(fs, fs->used + 1u) != 0)
          return scan_refused(fs, saved,
                              "[EXFAT] node table full; directory listing refused\n");
        node.parent = ino;
        fs->nodes[fs->used++] = node;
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
    if (fs->nodes[i].parent == dir && equal_name(fs, fs->nodes[i].name, name))
      return i + 1u;
  return 0;
}

static int readdir(vfs_fs_t *view, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  exfat_fs_t *fs = view->ctx;
  if (scan_dir(fs, dir) != 0) return -1;
  for (UINT32 i = 1; i < fs->used; i++)
    if (fs->nodes[i].parent == dir) cb(arg, i + 1u, fs->nodes[i].name);
  return 0;
}

static int stat(vfs_fs_t *view, UINT32 ino, UINT64 *size, UINT16 *mode) {
  exfat_fs_t *fs = view->ctx;
  if (ino == 0u || ino > fs->used) return -1;
  exfat_node_t *node = &fs->nodes[ino - 1u];
  if (size != NULL) *size = node->size;
  if (mode != NULL) *mode = node->directory ? VFS_MODE_DIR : VFS_MODE_FILE;
  return 0;
}

static INT64 read_file(vfs_fs_t *view, UINT32 ino, UINT64 off, void *buf,
                       UINT32 len) {
  exfat_fs_t *fs = view->ctx;
  if (ino == 0u || ino > fs->used || fs->nodes[ino - 1u].directory) return -1;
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
  fs->fat = le32(boot + 80);
  UINT32 fat_len = le32(boot + 84);
  fs->heap = le32(boot + 88);
  fs->clusters = le32(boot + 92);
  UINT32 root = le32(boot + 96);
  fs->cluster_sectors = 1u << boot[109];

  if (fs->spb < spb || fs->spb % spb != 0u || fs->sectors < 24u ||
      fs->sectors > count / fs->spb || fs->fat < 24u ||
      fs->heap >= fs->sectors ||
      fs->fat + (UINT64)fat_len * boot[110] > fs->heap ||
      (UINT64)fat_len * fs->sector_bytes < (fs->clusters + 2ULL) * 4u ||
      fs->clusters > 0xfffffff5u || !valid_cluster(fs, root) ||
      (UINT64)fs->clusters * fs->cluster_sectors > fs->sectors - fs->heap)
    return -1;
  if (boot[110] == 2u && (boot[106] & 1u)) fs->fat += fat_len;
  if (check_boot(fs, boot) != 0) return -1;

  if (nodes_reserve(fs, 1u) != 0) return -1;
  fs->used = 1;
  fs->nodes[0].first = root;
  fs->nodes[0].directory = 1;
  upcase_load(fs, root);
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_EXFAT;
  view->ctx = fs;
  view->root = EXFAT_ROOT;
  view->readonly = 1;
  view->lookup = lookup;
  view->readdir = readdir;
  view->stat = stat;
  view->read = read_file;
  view->sync = sync_ro;
  view->statfs = statfs_fs;
  return 0;
}

void exfat_unmount(exfat_fs_t *fs) {
  if (fs->nodes != NULL) kfree(fs->nodes);
  memset(fs, 0, sizeof(*fs));
}
