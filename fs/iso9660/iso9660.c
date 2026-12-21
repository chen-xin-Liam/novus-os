/**
 * Novus OS - read-only ISO 9660 / Joliet / Rock Ridge volume reader.
 */
#include "iso9660.h"

/* One line per boot per failure kind: a caller (shell `ls`, the installer)
 * may retry a damaged directory many times, and a disc that cannot be read
 * must not flood the serial log. */
static UINT32 iso_reported;

/* One line per boot per geometry problem: a refused volume is asked about from
 * several call sites (the mount table probe, the file manager, the installer),
 * and each of them must not print its own copy. */
static UINT32 iso_geom_reported;

static UINT32 le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT32 le16(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8);
}

/* Rock Ridge ("SP"/"NM") support lives further down; mount() needs the first
 * of the two to decide whether names may be read from the System Use Area. */
static int rr_declared(const UINT8 *rec, UINT32 rec_len);

static int str_eq(const char *a, const char *b) {
  UINTN i = 0;

  for (;; i++) {
    if (a[i] != b[i]) {
      return 0;
    }
    if (a[i] == '\0') {
      return 1;
    }
  }
}

static int dev_read_bytes(iso9660_fs_t *fs, UINT64 byte_off, void *dst,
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

static int read_sector(iso9660_fs_t *fs, UINT32 lba, UINT8 *buf) {
  return dev_read_bytes(fs, (UINT64)lba * ISO9660_SECTOR, buf,
                        ISO9660_SECTOR);
}

int iso9660_mount(iso9660_fs_t *fs, blkdev_t *dev) {
  UINT8  vd[ISO9660_SECTOR];
  UINT32 prim_lba = 0;
  UINT32 prim_size = 0;
  UINT32 prim_vol = 0;
  UINT32 prim_lbs = 0;
  UINT32 jol_lba = 0;
  UINT32 jol_size = 0;
  UINT32 jol_vol = 0;
  UINT32 jol_lbs = 0;
  UINT32 lbs;
  UINT32 cap_blocks;
  UINT32 lba;
  /* The chosen descriptor's root directory record, kept for the SUSP check:
   * the "SP" entry that turns "NM" into a name lives in this one record. */
  UINT8  root_rec[256];
  UINT32 root_rec_len = 0;

  if (fs == NULL || dev == NULL) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->spb = blkdev_sectors_per_block(dev);

  /* dev_read_bytes() rounds a byte offset down to a device block with a bit
   * mask - which is only "round down" when the block is a power of two number
   * of 512-byte sectors. A three-sector block would silently read a block that
   * is not the one holding the bytes asked for. */
  if (fs->spb == 0u || (fs->spb & (fs->spb - 1u)) != 0u ||
      fs->spb > BLKDEV_BLOCK_MAX / 512u) {
    kputs("[ISO9660] device block size is not a power-of-two multiple of 512\n");
    return -1;
  }
  for (lba = 16u; lba < 48u; lba++) {
    if (read_sector(fs, lba, vd) != 0 ||
        memcmp(vd + 1, "CD001", 5) != 0) {
      break;
    }
    if (vd[0] == 255u) {
      break;
    }
    if (vd[0] == 1u && prim_lba == 0u) {
      prim_lba = le32(vd + 158);
      prim_size = le32(vd + 166);
      /* Volume Space Size (ECMA-119 8.4.8) is the whole volume in this
       * volume's own logical blocks, both-endian at 80/84. The low copy is the
       * one every reader uses. */
      prim_vol = le32(vd + 80);
      /* Logical Block Size (ECMA-119 8.4.3): both-endian 16-bit at 128/130. */
      prim_lbs = le16(vd + 128);
      root_rec_len = vd[156];
      if (root_rec_len > sizeof(root_rec)) {
        root_rec_len = sizeof(root_rec);
      }
      memcpy(root_rec, vd + 156, root_rec_len);
    }
    if (vd[0] == 2u && memcmp(vd + 88, "%/E", 3) == 0 &&
        jol_lba == 0u) {
      jol_lba = le32(vd + 158);
      jol_size = le32(vd + 166);
      jol_vol = le32(vd + 80);
      jol_lbs = le16(vd + 128);
    }
  }
  if (jol_lba != 0u) {
    fs->joliet = 1u;
    fs->root_lba = jol_lba;
    fs->root_size = jol_size;
    /* The size has to come from the same descriptor the root did: a disc whose
     * Joliet tree differs from the primary one (a rebuilt or a mixed image)
     * would otherwise report the other tree's volume size. */
    fs->vol_blocks = jol_vol;
    lbs = jol_lbs;
  } else if (prim_lba != 0u) {
    fs->root_lba = prim_lba;
    fs->root_size = prim_size;
    fs->vol_blocks = prim_vol;
    lbs = prim_lbs;
  } else {
    return -1;
  }
  /* Logical Block Size (ECMA-119 8.4.3, both-endian 16-bit at 128/130): the
   * unit every extent number and Volume Space Size on the disc counts in. This
   * reader addresses the medium in 2048-byte sectors and finds the descriptor
   * set at byte 32768, so a volume mastered with 512- or 1024-byte logical
   * blocks puts its descriptors somewhere else entirely - reading it as if the
   * unit were always 2048 returned the wrong bytes for every file on the disc
   * while the mount reported success. Such a volume is refused, once, with the
   * size it asked for. Zero is not a legal size but is what an image whose
   * descriptor never filled the field in carries; it is taken as 2048 so such
   * an image still opens. */
  if (lbs != 0u && lbs != ISO9660_SECTOR) {
    if (iso_geom_reported < 1u) {
      iso_geom_reported++;
      kputs("[ISO9660] unsupported logical block size ");
      kputs_hex(lbs);
      kputs("; this reader only addresses 2048-byte blocks\n");
    }
    return -1;
  }
  /* How many of this volume's blocks the medium actually holds: sector_count is
   * in 512-byte units. A descriptor is free to state any Volume Space Size - a
   * truncated download keeps the mastering tool's number - and `df` answering
   * with it hands the reader a capacity the disc does not have. */
  cap_blocks = (dev->sector_count != 0u)
                   ? (UINT32)((dev->sector_count * 512u) / ISO9660_SECTOR)
                   : 0u;
  if (cap_blocks != 0u && fs->vol_blocks > cap_blocks) {
    if (iso_geom_reported < 1u) {
      iso_geom_reported++;
      kputs("[ISO9660] volume declares ");
      kputs_hex(fs->vol_blocks);
      kputs(" blocks but the medium holds ");
      kputs_hex(cap_blocks);
      kputs("; reporting the medium\n");
    }
    fs->vol_blocks = cap_blocks;
  }
  /* The root directory has to be on the medium. A descriptor pointing outside
   * it produced a mount that answered, then returned I/O errors for every
   * lookup; refusing here says what is wrong once, at the place it is wrong. */
  if (cap_blocks != 0u) {
    UINT32 root_blocks =
        (fs->root_size + ISO9660_SECTOR - 1u) / ISO9660_SECTOR;

    if (root_blocks == 0u) {
      root_blocks = 1u;
    }
    if (fs->root_lba >= cap_blocks || root_blocks > cap_blocks - fs->root_lba) {
      if (iso_geom_reported < 1u) {
        iso_geom_reported++;
        kputs("[ISO9660] root directory extent lies outside the medium\n");
      }
      return -1;
    }
  }
  /* Rock Ridge names only matter when Joliet did not already answer with the
   * real ones; on a disc carrying both, the two agree and Joliet is already
   * read. On a Linux-burned disc there is no Joliet at all - that is exactly
   * the volume whose entries used to list as 8.3. */
  if (fs->joliet == 0u) {
    fs->rr = (UINT8)(rr_declared(root_rec, root_rec_len) != 0 ? 1u : 0u);
  }
  if (fs->root_size == 0u) {
    fs->root_size = ISO9660_SECTOR;
  }
  fs->used_nodes = 2u;
  fs->nodes[ISO9660_ROOT_INO].used = 1u;
  fs->nodes[ISO9660_ROOT_INO].is_dir = 1u;
  fs->nodes[ISO9660_ROOT_INO].parent = 0u;
  fs->nodes[ISO9660_ROOT_INO].ext_lba[0] = fs->root_lba;
  fs->nodes[ISO9660_ROOT_INO].ext_size[0] = fs->root_size;
  fs->nodes[ISO9660_ROOT_INO].size = (UINT64)fs->root_size;
  fs->nodes[ISO9660_ROOT_INO].nextents = 1u;
  fs->nodes[ISO9660_ROOT_INO].name[0] = '\0';
  fs->mounted = 1u;
  return 0;
}

void iso9660_unmount(iso9660_fs_t *fs) {
  if (fs != NULL) {
    fs->mounted = 0u;
    fs->dev = NULL;
  }
}

/* Encode one code point as UTF-8 into `out`, which has room for four bytes.
 * Returns the byte count. */
static UINT32 utf8_put(char *out, UINT32 cp) {
  if (cp < 0x80u) {
    out[0] = (char)cp;
    return 1u;
  }
  if (cp < 0x800u) {
    out[0] = (char)(0xC0u | (cp >> 6));
    out[1] = (char)(0x80u | (cp & 0x3Fu));
    return 2u;
  }
  if (cp < 0x10000u) {
    out[0] = (char)(0xE0u | (cp >> 12));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
    return 3u;
  }
  out[0] = (char)(0xF0u | (cp >> 18));
  out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
  out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
  out[3] = (char)(0x80u | (cp & 0x3Fu));
  return 4u;
}

/* Decode a directory record's identifier. Joliet stores UCS-2BE, which is
 * re-encoded as UTF-8 because that is what the VFS ABI and every string the
 * kernel draws use: "中文.txt" used to list as "??.txt", so the file could
 * not be typed at a prompt and a lookup for its real name missed it. A name
 * longer than the VFS limit is cut on a code point boundary, and an unpaired
 * surrogate becomes U+FFFD, so a damaged name still lists. ISO 9660 primary
 * names are d-characters and stay byte-for-byte. */
static void decode_name(iso9660_fs_t *fs, const UINT8 *id, UINT32 len,
                        char *out) {
  UINT32 i;
  UINT32 n = 0;

  if (fs->joliet != 0u) {
    for (i = 0; i + 1u < len; i += 2u) {
      UINT32 cp = ((UINT32)id[i] << 8) | (UINT32)id[i + 1u];
      char   enc[4];
      UINT32 need;
      UINT32 k;

      if (cp >= 0xD800u && cp <= 0xDBFFu && i + 3u < len) {
        UINT32 lo = ((UINT32)id[i + 2u] << 8) | (UINT32)id[i + 3u];

        if (lo >= 0xDC00u && lo <= 0xDFFFu) {
          cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
          i += 2u;
        } else {
          cp = 0xFFFDu;
        }
      } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
        cp = 0xFFFDu;
      }
      need = utf8_put(enc, cp);
      if (n + need > VFS_NAME_MAX - 1u) {
        break; /* no room for the whole code point: stop on a boundary */
      }
      for (k = 0; k < need; k++) {
        out[n++] = enc[k];
      }
    }
  } else {
    for (i = 0; i < len && n + 1u < VFS_NAME_MAX; i++) {
      out[n++] = (id[i] < 0x80u) ? (char)id[i] : '?';
    }
  }
  /* ISO 9660 primary names carry a ";1" version suffix. */
  if (n >= 2u && out[n - 2u] == ';' && out[n - 1u] == '1') {
    n -= 2u;
  }
  /* A primary name with no extension is "README.;1": dropping the version
   * leaves a trailing dot, and a lookup for "README" then missed the file.
   * Joliet keeps whatever the disc builder wrote, dots included. */
  if (fs->joliet == 0u && n > 1u && out[n - 1u] == '.') {
    n--;
  }
  out[n] = '\0';
}

/* ---- Rock Ridge (SUSP) names ------------------------------------------
 *
 * A disc built on Linux (`genisoimage -R`, xorriso's default) keeps the real
 * names in the System Use Area of each directory record as SUSP entries; the
 * ISO identifier beside them is the 8.3 upper-case form. Reading only that
 * identifier turned "Read Me.txt" into "READ_ME.TXT" (and two names differing
 * past byte 8 into the same one), so a file could not be opened by the name
 * its own volume lists. The entries used here:
 *
 *   SP  4 bytes of len/version/"SP"/0xBE/0xEF, in the *root* record only.
 *       Its presence is what makes "NM" trustworthy: other extensions also
 *       write opaque bytes into this area.
 *   NM  flags byte + name bytes; bit0 says another NM carries the rest,
 *       bits 1 and 2 mark the "." and ".." names and are not file names.
 *
 * A continuation area ("CE") is not followed: a name split across one keeps
 * the ISO identifier rather than half of the long one. Damaged or over-long
 * entries stop the walk, and the caller falls back to the ISO name. */

/* Does this record's System Use Area declare SUSP with Rock Ridge? */
static int rr_declared(const UINT8 *rec, UINT32 rec_len) {
  UINT32 nlen;
  UINT32 p;

  if (rec == NULL || rec_len < 34u) {
    return 0;
  }
  nlen = rec[32];
  p = 33u + nlen;
  if ((nlen & 1u) == 0u) {
    p++; /* ISO 9660 9.1.12: a padding byte follows an even identifier */
  }
  while (p + 4u <= rec_len) {
    UINT32 elen = rec[p];

    if (elen == 0u) {
      return 0; /* rest of the area is padding */
    }
    if (elen < 4u || p + elen > rec_len) {
      return 0;
    }
    if (rec[p + 2u] == 'S' && rec[p + 3u] == 'P' && elen >= 7u &&
        rec[p + 4u] == 0xBEu && rec[p + 5u] == 0xEFu) {
      return 1;
    }
    p += elen;
  }
  return 0;
}

/* A long Rock Ridge name does not fit the record: a directory record's length
 * is one byte, so once "PX"/"TF"/"SL" and a long "NM" pass 255 the rest of the
 * name moves into a continuation area and the record keeps only a "CE" entry
 * pointing at it. That is what xorriso and genisoimage write for ordinary long
 * file names, and a reader that ignores "CE" lists those files under their
 * 8.3 identifier - the name the volume meant cannot be opened.
 *
 * RR_CE_MAX bounds the read: the pointer is disc data, so a damaged one is a
 * request for an arbitrary length at an arbitrary block. RR_CE_DEPTH bounds
 * the chain, because a "CE" can point at an area holding another "CE". */
#define RR_CE_MAX   2048u
#define RR_CE_DEPTH 3u

static UINT8 g_rr_ce[RR_CE_MAX];

typedef struct {
  char   name[VFS_NAME_MAX + 1u];
  UINT32 n;
  int    pending;  /* the last "NM" said the name continues */
  int    overlong; /* more bytes than the VFS name limit */
  int    pseudo;   /* a "self"/"parent" pseudo-name, not a file name */
} rr_acc_t;

/* Walk one System Use Area: append its "NM" bytes to `acc` and keep the first
 * "CE" pointer. Returns 0, or -1 when the area cannot be trusted. */
static int rr_walk(const UINT8 *area, UINT32 len, rr_acc_t *acc,
                   UINT32 *ce_lba, UINT32 *ce_off, UINT32 *ce_len) {
  UINT32 p = 0;

  while (p + 4u <= len) {
    UINT32 elen = area[p];
    UINT8  flags;
    UINT32 k;

    if (elen == 0u) {
      break; /* padding to the end of the record */
    }
    if (elen < 4u || p + elen > len) {
      return -1; /* a length that leaves the area: nothing after it is real */
    }
    if (area[p + 2u] == 'N' && area[p + 3u] == 'M') {
      if (elen < 5u) {
        return -1;
      }
      flags = area[p + 4u];
      acc->pending = (flags & 0x01u) != 0u;
      if ((flags & 0x06u) != 0u) {
        /* "self" or "parent" pseudo-name, not something to look up. */
        acc->pseudo = 1;
        if (acc->pending != 0) {
          return -1;
        }
        p += elen;
        continue;
      }
      for (k = 5u; k < elen; k++) {
        if (acc->n + 1u >= (UINT32)VFS_NAME_MAX) {
          acc->overlong = 1;
          return -1;
        }
        acc->name[acc->n++] = (char)area[p + k];
      }
      p += elen;
      continue;
    }
    if (area[p + 2u] == 'C' && area[p + 3u] == 'E' && elen >= 28u &&
        *ce_len == 0u) {
      *ce_lba = le32(area + p + 4u);
      *ce_off = le32(area + p + 12u);
      *ce_len = le32(area + p + 20u);
    }
    p += elen;
  }
  return 0;
}

/* Assemble the name from the "NM" entries of a record, following "CE" into
 * every continuation area. Returns 1 when a complete name was assembled, 0
 * when there is none, it is damaged, or it does not fit the VFS limit (a
 * partial name would name nothing: the caller keeps the ISO identifier). */
static int rr_name(iso9660_fs_t *fs, const UINT8 *sua, UINT32 len,
                   char *out) {
  rr_acc_t acc;
  UINT32   hops = 0u;
  UINT32   n;

  if (fs == NULL || sua == NULL || out == NULL) {
    return 0;
  }
  memset(&acc, 0, sizeof(acc));
  out[0] = '\0';
  for (;;) {
    UINT32 ce_lba = 0u;
    UINT32 ce_off = 0u;
    UINT32 ce_len = 0u;

    if (rr_walk(sua, len, &acc, &ce_lba, &ce_off, &ce_len) != 0) {
      return 0;
    }
    if (acc.pseudo != 0) {
      return 0;
    }
    if (ce_len == 0u) {
      break;
    }
    if (++hops > RR_CE_DEPTH || ce_len > RR_CE_MAX) {
      return 0;
    }
    if (dev_read_bytes(fs, (UINT64)ce_lba * ISO9660_SECTOR + (UINT64)ce_off,
                       g_rr_ce, ce_len) != 0) {
      return 0;
    }
    sua = g_rr_ce;
    len = ce_len;
  }
  if (acc.pending != 0 || acc.overlong != 0) {
    /* A prefix is not the file's name, and neither is a cut one: keep the
     * ISO identifier. */
    return 0;
  }
  n = acc.n;
  acc.name[n] = '\0';
  /* A name the VFS cannot address ("/" would split the path, NUL ends it)
   * is no better than the ISO identifier. The two relative names are not
   * file names either: a record renamed to "." would shadow the directory
   * itself on every lookup. */
  if (n == 0u) {
    return 0;
  }
  if ((n == 1u && acc.name[0] == '.') ||
      (n == 2u && acc.name[0] == '.' && acc.name[1] == '.')) {
    return 0;
  }
  {
    UINT32 k;

    for (k = 0; k < n; k++) {
      if (acc.name[k] == '/' || acc.name[k] == '\0') {
        return 0;
      }
    }
  }
  memcpy(out, acc.name, (UINTN)n + 1u);
  return 1;
}

static int scan_dir(iso9660_fs_t *fs, UINT32 dir) {
  UINT8  sec[ISO9660_SECTOR];
  UINT32 lba;
  UINT32 total;
  UINT32 s;
  UINT32 mark;
  UINT32 pending = 0u; /* node still collecting multi-extent records */
  int    rc = 0;

  if (dir == 0u || dir >= ISO9660_MAX_NODES || !fs->nodes[dir].used ||
      !fs->nodes[dir].is_dir) {
    return -1;
  }
  if (fs->nodes[dir].scanned != 0u) {
    return 0;
  }
  mark = fs->used_nodes;
  lba = fs->nodes[dir].ext_lba[0];
  total = (fs->nodes[dir].ext_size[0] + ISO9660_SECTOR - 1u) /
          ISO9660_SECTOR;
  if (total == 0u) {
    total = 1u;
  }
  for (s = 0; s < total && rc == 0; s++) {
    UINT32 off = 0;

    if (read_sector(fs, lba + s, sec) != 0) {
      rc = -1;
      break;
    }
    while (off + 33u <= ISO9660_SECTOR) {
      UINT32       rec = sec[off];
      UINT32       nlen;
      UINT32       extent;
      UINT32       size;
      UINT8        flags;
      char         name[VFS_NAME_MAX + 1u];
      UINT32       ino;
      iso9660_node_t *nd;

      if (rec == 0u) {
        break; /* rest of this sector is padding */
      }
      /* A record that runs past the sector, or one shorter than the fixed
       * header, means the directory is damaged. Stopping here and reporting
       * success would hand the caller a listing that looks complete. */
      if (rec < 33u || off + rec > ISO9660_SECTOR) {
        rc = -1;
        break;
      }
      nlen = sec[off + 32u];
      if (nlen == 0u || off + 33u + nlen > ISO9660_SECTOR) {
        rc = -1;
        break;
      }
      if (nlen == 1u && (sec[off + 33u] == 0x00u ||
                         sec[off + 33u] == 0x01u)) {
        off += rec;
        continue; /* "." and ".." */
      }
      extent = le32(sec + off + 2u);
      size = le32(sec + off + 10u);
      flags = sec[off + 25u];
      decode_name(fs, sec + off + 33u, nlen, name);
      if (fs->rr != 0u) {
        /* The System Use Area follows the identifier and its padding byte
         * and runs to the end of this record. */
        UINT32 sua = off + 33u + nlen;
        char   rrname[VFS_NAME_MAX + 1u];

        if ((nlen & 1u) == 0u) {
          sua++;
        }
        if (sua < off + rec &&
            rr_name(fs, sec + sua, off + rec - sua, rrname) != 0) {
          UINT32 k;

          for (k = 0; k + 1u < sizeof(name) && rrname[k] != '\0'; k++) {
            name[k] = rrname[k];
          }
          name[k] = '\0';
        }
      }
      if (name[0] == '\0') {
        rc = -1;
        break;
      }
      if (pending != 0u) {
        /* The record after one with flag 0x80 continues the same file: same
         * name, next extent. Anything else means the pair was torn, and the
         * file the first record described is missing its tail. */
        nd = &fs->nodes[pending];
        if ((flags & 0x02u) != 0u) {
          rc = -1;
          break;
        }
        if (!str_eq(nd->name, name)) {
          rc = -1;
          break;
        }
        if (nd->nextents >= ISO9660_MAX_EXTENTS) {
          rc = -3;
          break;
        }
        nd->ext_lba[nd->nextents] = extent;
        nd->ext_size[nd->nextents] = size;
        nd->nextents++;
        nd->size += (UINT64)size;
        if ((flags & 0x80u) == 0u) {
          pending = 0u;
        }
        off += rec;
        continue;
      }
      if (fs->used_nodes >= ISO9660_MAX_NODES) {
        rc = -2;
        break;
      }
      ino = fs->used_nodes++;
      nd = &fs->nodes[ino];
      nd->used = 1u;
      nd->parent = dir;
      nd->ext_lba[0] = extent;
      nd->ext_size[0] = size;
      nd->size = (UINT64)size;
      nd->nextents = 1u;
      nd->is_dir = (UINT8)((flags & 0x02u) != 0u);
      nd->scanned = 0u;
      {
        UINTN k;
        for (k = 0; k + 1u < sizeof(nd->name) && name[k] != '\0'; k++) {
          nd->name[k] = name[k];
        }
        nd->name[k] = '\0';
      }
      if ((flags & 0x80u) != 0u) {
        /* Directories are never split; a 0x80 on one is a broken record. */
        if (nd->is_dir != 0u) {
          rc = -1;
          break;
        }
        pending = ino;
      }
      off += rec;
    }
  }
  if (pending != 0u && rc == 0) {
    rc = -1; /* the multi-extent chain ran off the end of the directory */
  }
  if (rc != 0) {
    /* A half-read directory is not a directory. Roll back every node this
     * attempt created and leave the directory unscanned, so the next lookup
     * re-reads it from the disc instead of answering from a truncated
     * listing for the rest of the boot. */
    UINT32 i;

    for (i = mark; i < fs->used_nodes; i++) {
      memset(&fs->nodes[i], 0, sizeof(fs->nodes[i]));
    }
    fs->used_nodes = mark;
    if (iso_reported < 8u) {
      iso_reported++;
      kputs(rc == -2 ? "[ISO9660] node table full, directory listing rejected\n"
           : rc == -3 ? "[ISO9660] multi-extent file longer than the extent table\n"
                      : "[ISO9660] directory record damaged, listing rejected\n");
    }
    return -1;
  }
  fs->nodes[dir].scanned = 1u;
  return 0;
}

UINT32 iso9660_lookup(iso9660_fs_t *fs, UINT32 dir, const char *name) {
  UINT32 i;

  if (fs == NULL || !fs->mounted || name == NULL ||
      scan_dir(fs, dir) != 0) {
    return 0;
  }
  for (i = 1; i < fs->used_nodes; i++) {
    if (fs->nodes[i].used && fs->nodes[i].parent == dir &&
        str_eq(fs->nodes[i].name, name)) {
      return i;
    }
  }
  return 0;
}

int iso9660_readdir(iso9660_fs_t *fs, UINT32 dir, vfs_readdir_cb cb,
                    void *arg) {
  UINT32 i;

  if (fs == NULL || cb == NULL || scan_dir(fs, dir) != 0) {
    return -1;
  }
  for (i = 1; i < fs->used_nodes; i++) {
    if (fs->nodes[i].used && fs->nodes[i].parent == dir) {
      cb(arg, i, fs->nodes[i].name);
    }
  }
  return 0;
}

int iso9660_stat(iso9660_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  if (fs == NULL || ino == 0u || ino >= fs->used_nodes ||
      !fs->nodes[ino].used) {
    return -1;
  }
  if (size != NULL) {
    *size = fs->nodes[ino].is_dir ? 0u : fs->nodes[ino].size;
  }
  if (mode != NULL) {
    *mode = fs->nodes[ino].is_dir ? VFS_MODE_DIR : VFS_MODE_FILE;
  }
  return 0;
}

/* Volume size for `df` and the file manager's status line. A pressed disc has
 * no allocation table, so the only size it states is the Volume Space Size it
 * was mastered with; free space is 0 by definition, because the media cannot
 * be written. Both answers used to be "unknown" - the adapter never set the
 * hook - so `df` on a mounted CD and on the live ISO itself printed nothing
 * while Windows shows the disc's capacity for the same media. */
int iso9660_statfs(iso9660_fs_t *fs, UINT64 *total, UINT64 *freeb,
                   const char **fstype) {
  if (fs == NULL || fs->mounted == 0u || fs->vol_blocks == 0u) {
    return -1;
  }
  if (total != NULL) {
    *total = (UINT64)fs->vol_blocks * ISO9660_SECTOR;
  }
  if (freeb != NULL) {
    *freeb = 0u;
  }
  if (fstype != NULL) {
    /* Same spelling as vfs_kind_name(), so a back-end test can link this
     * without the dispatch layer. */
    *fstype = "ISO9660";
  }
  return 0;
}

INT64 iso9660_read(iso9660_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                   UINT32 len) {
  iso9660_node_t *nd;
  UINT8  *out = (UINT8 *)buf;
  UINT64  skip;
  UINT32  done = 0u;
  UINT32  i;

  if (fs == NULL || ino == 0u || ino >= fs->used_nodes ||
      !fs->nodes[ino].used || fs->nodes[ino].is_dir || buf == NULL) {
    return -1;
  }
  nd = &fs->nodes[ino];
  if (off >= nd->size) {
    return 0;
  }
  if ((UINT64)len > nd->size - off) {
    len = (UINT32)(nd->size - off);
  }
  /* A file split over several records reads as one stream: walk the extents
   * until the byte range asked for is covered. */
  skip = off;
  for (i = 0; i < nd->nextents && done < len; i++) {
    UINT64 elen = (UINT64)nd->ext_size[i];
    UINT32 chunk;

    if (skip >= elen) {
      skip -= elen;
      continue;
    }
    chunk = (UINT32)(elen - skip);
    if (chunk > len - done) {
      chunk = len - done;
    }
    if (dev_read_bytes(fs, (UINT64)nd->ext_lba[i] * ISO9660_SECTOR + skip,
                       out + done, chunk) != 0) {
      return -1;
    }
    done += chunk;
    skip = 0u;
  }
  return (INT64)done;
}



