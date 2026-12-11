/**
 * Novus OS - mount configuration, device binding and auto detection.
 *
 * /.novusfs/mounts.json is read once at boot and on `mount -a`. Its fixed
 * keys name a mount point, a logical device and a file system type. Runtime
 * mount/umount never writes the file back: a change to a protected block
 * would invalidate the Merkle root the next boot verifies.
 *
 * Logical device names (diskN / usbN / cdromN) are derived from the block
 * layer's flags, so drivers keep their own names (ahci00, usb00, ...).
 */
#include "mountcfg.h"
#include "vfs.h"
#include "nvus_paths.h"
#include "blkdev.h"
#include "novusfs.h"
#include "fat.h"
#include "../fs/exfat/exfat.h"
#include "iso9660.h"
#include "../fs/ext4/ext4.h"
#include "../fs/ntfs/ntfs.h"

#define NOVUS_LAYOUT_WANT_MOUNTS
#include "rootfs_layout.h"

#define MOUNTCFG_SLOTS     VFS_MOUNT_MAX
#define MOUNTCFG_PER_KIND  2u
#define MOUNTCFG_PROBE_LEN 4096u

typedef struct {
  char path[64];
  char dev[16];
  char fstype[12];
  UINT8 readonly;
} cfg_entry_t;

typedef struct {
  char      logical[16];
  blkdev_t *dev;
} cfg_dev_t;

static cfg_dev_t   g_devmap[BLKDEV_MAX_DEVICES];
static UINTN       g_devmap_count;
static cfg_entry_t g_entries[MOUNTCFG_MAX_ENTRIES];
static UINT32      g_entry_count;

/* Which file system a mount is. Declared here because the slot table
 * below is indexed by it. */
typedef enum {
  FS_AUTO = 0,
  FS_NOVUSFS,
  FS_EXT4,
  FS_NTFS,
  FS_FAT,
  FS_ISO9660,
  FS_EXFAT
} cfg_fs_kind_t;

static vfs_fs_t     g_views[MOUNTCFG_SLOTS];
static exfat_fs_t   g_exfat[MOUNTCFG_PER_KIND];
static fat_fs_t     g_fat[MOUNTCFG_PER_KIND];
static iso9660_fs_t g_iso[MOUNTCFG_PER_KIND];
static novusfs_fs_t g_novus[MOUNTCFG_PER_KIND];
static ext4_fs_t    g_ext4[MOUNTCFG_PER_KIND];
static ntfs_fs_t    g_ntfs[MOUNTCFG_PER_KIND];

/* One flag per (filesystem kind, back-end slot). These used to be
 * free-running counters that only ever grew: mounting and unmounting one USB
 * stick twice consumed both slots a type has, and every later mount of that
 * type failed - silently, because mount_kind() had no message for it. A slot
 * is held only while a mount uses it, so umount hands it back and the stick
 * can be mounted again. */
static UINT8 g_slot_used[FS_EXFAT + 1u][MOUNTCFG_PER_KIND];

/* ------------------------------------------------------------------ */
/* Small bounded string helpers (freestanding: no libc)                 */
/* ------------------------------------------------------------------ */

static UINTN c_len(const char *s, UINTN cap) {
  UINTN n = 0;

  if (s == NULL) {
    return 0;
  }
  while (n < cap && s[n] != '\0') {
    n++;
  }
  return n;
}

static int c_eq(const char *a, const char *b) {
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

static void c_copy(char *dst, UINTN cap, const char *src) {
  UINTN i = 0;

  if (src != NULL) {
    while (i + 1u < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static int internal_dev(const char *name) {
  /* "liveimg" is deliberately NOT skipped: on installation media it is a
   * real block device with a valid NovusFS volume, and exposing it at
   * /disk0 is what makes the mount points usable without extra hardware. */
  static const char *skip[] = {"ramdisk", "novusinst", "uefi"};
  UINT32 i;

  if (name == NULL) {
    return 1;
  }
  for (i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
    UINTN k = 0;
    while (skip[i][k] != '\0' && name[k] == skip[i][k]) {
      k++;
    }
    if (skip[i][k] == '\0') {
      return 1;
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* mounts.json                                                         */
/* ------------------------------------------------------------------ */

static int read_mounts_text(char *buf, UINTN cap) {
  vfs_fs_t *root = vfs_root();
  UINT32    ino;
  UINT64    size = 0;
  UINT16    mode = 0;
  INT64     n;

  if (root == NULL) {
    return -1;
  }
  ino = vfs_lookup_path(root, NVUS_MOUNTS_FILE);
  if (ino == 0u || root->stat(root, ino, &size, &mode) != 0 ||
      size == 0u || size >= cap) {
    return -1;
  }
  n = root->read(root, ino, 0, buf, (UINT32)size);
  if (n <= 0) {
    return -1;
  }
  buf[n] = '\0';
  return (int)n;
}

/* Find "key":"value" on one flat JSON line. No escapes and no nesting are
 * part of the format, so a bounded byte scan is enough. */
static int json_value(const char *line, const char *key, char *out,
                      UINTN cap) {
  char  pat[24];
  UINTN klen = c_len(key, 16u);
  UINTN i;
  UINTN j = 0;

  c_copy(pat, sizeof(pat), "\"");
  for (i = 0; i < klen; i++) {
    pat[1u + i] = key[i];
  }
  pat[1u + klen] = '"';
  pat[2u + klen] = ':';
  pat[3u + klen] = '"';
  pat[4u + klen] = '\0';
  for (i = 0; line[i] != '\0'; i++) {
    UINTN k = 0;

    while (k < 4u + klen && line[i + k] == pat[k]) {
      k++;
    }
    if (k != 4u + klen) {
      continue;
    }
    i += k;
    while (line[i] != '\0' && line[i] != '"' && j + 1u < cap) {
      out[j++] = line[i++];
    }
    out[j] = '\0';
    return (j == 0u) ? -1 : 0;
  }
  return -1;
}

static int path_allowed(const char *path) {
  UINT32 i;

  for (i = 0; i < sizeof(novus_layout_mounts) /
                  sizeof(novus_layout_mounts[0]); i++) {
    if (c_eq(novus_layout_mounts[i].path, path)) {
      return 1;
    }
  }
  return 0;
}

static UINT32 parse_mounts(const char *text) {
  const char *p = text;
  UINT32      n = 0;

  while (*p != '\0' && n < MOUNTCFG_MAX_ENTRIES) {
    char        line[256];
    UINTN       len = 0;
    char        options[8];
    cfg_entry_t e;

    while (*p != '\0' && *p != '\n' && len + 1u < sizeof(line)) {
      line[len++] = *p++;
    }
    line[len] = '\0';
    if (*p == '\n') {
      p++;
    }
    memset(&e, 0, sizeof(e));
    if (json_value(line, "path", e.path, sizeof(e.path)) != 0 ||
        json_value(line, "dev", e.dev, sizeof(e.dev)) != 0 ||
        json_value(line, "fstype", e.fstype, sizeof(e.fstype)) != 0 ||
        json_value(line, "options", options, sizeof(options)) != 0) {
      continue;
    }
    if (!path_allowed(e.path) || c_eq(e.path, "/")) {
      continue;
    }
    e.readonly = (UINT8)c_eq(options, "ro");
    g_entries[n++] = e;
  }
  return n;
}

/* ------------------------------------------------------------------ */
/* Devices                                                            */
/* ------------------------------------------------------------------ */

/* Write "<prefix><n>" into `out` (16 bytes of logical name). Two digits are
 * enough for a hundred devices of one class, which is far past what the block
 * layer holds; the guard in build_devmap() is the backstop. */
static void devmap_name(char *out, const char *prefix, UINTN n) {
  UINTN i = 0;

  while (prefix[i] != '\0' && i < 12u) {
    out[i] = prefix[i];
    i++;
  }
  if (n >= 10u) {
    out[i++] = (char)('0' + (n / 10u));
  }
  out[i++] = (char)('0' + (n % 10u));
  out[i] = '\0';
}

static void build_devmap(void) {
  UINTN i;
  UINTN disk = 0;
  UINTN usb = 0;
  UINTN cd = 0;

  memset(g_devmap, 0, sizeof(g_devmap));
  g_devmap_count = blkdev_count();
  if (g_devmap_count > BLKDEV_MAX_DEVICES) {
    g_devmap_count = BLKDEV_MAX_DEVICES;
  }
  for (i = 0; i < g_devmap_count; i++) {
    blkdev_t *dev = blkdev_get_at(i);
    char      name[16];

    if (dev == NULL || (dev->flags & BLKDEV_FLAG_BOOT_ONLY) != 0u ||
        internal_dev(dev->name)) {
      continue;
    }
    name[0] = '\0';
    /* Every detected device gets a name, not the first two of each class: the
     * old caps (diskN / usbN / cdromN with N < 2) left a third disk unnamed,
     * and an unnamed device cannot be named in the mount table or on the
     * shell's `mount` line at all - it was simply unreachable for the whole
     * boot. The single-digit name also used to be written as '0' + count,
     * which turned the eleventh device of a class into a punctuation mark. */
    if ((dev->flags & BLKDEV_FLAG_REMOVABLE) != 0u &&
        (dev->flags & BLKDEV_FLAG_READONLY) != 0u) {
      if (cd < 100u) {
        devmap_name(name, "cdrom", cd++);
      }
    } else if ((dev->flags & BLKDEV_FLAG_REMOVABLE) != 0u) {
      if (usb < 100u) {
        devmap_name(name, "usb", usb++);
      }
    } else if (disk < 100u) {
      devmap_name(name, "disk", disk++);
    }
    c_copy(g_devmap[i].logical, sizeof(g_devmap[i].logical), name);
    g_devmap[i].dev = dev;
  }
}

static blkdev_t *find_dev(const char *logical) {
  UINTN i;

  if (logical == NULL || logical[0] == '\0') {
    return NULL;
  }
  for (i = 0; i < g_devmap_count; i++) {
    if (g_devmap[i].dev != NULL &&
        c_eq(g_devmap[i].logical, logical)) {
      return g_devmap[i].dev;
    }
  }
  return blkdev_get_by_name(logical);
}

/* ------------------------------------------------------------------ */
/* Volume detection and mounting                                       */
/* ------------------------------------------------------------------ */

static cfg_fs_kind_t kind_from_name(const char *name) {
  if (c_eq(name, "novusfs")) return FS_NOVUSFS;
  if (c_eq(name, "ext4")) return FS_EXT4;
  if (c_eq(name, "exfat")) return FS_EXFAT;
  if (c_eq(name, "ntfs")) return FS_NTFS;
  if (c_eq(name, "fat")) return FS_FAT;
  if (c_eq(name, "iso9660")) return FS_ISO9660;
  return FS_AUTO;
}

static const char *kind_name(cfg_fs_kind_t kind) {
  switch (kind) {
  case FS_NOVUSFS: return "novusfs";
  case FS_EXT4: return "ext4";
  case FS_NTFS: return "ntfs";
  case FS_FAT: return "fat";
  case FS_EXFAT: return "exfat";
  case FS_ISO9660: return "iso9660";
  default: return "auto";
  }
}

static cfg_fs_kind_t detect_kind(blkdev_t *dev) {
  UINT8  probe[MOUNTCFG_PROBE_LEN];
  UINT8  vd[ISO9660_SECTOR];
  UINT32 spb = blkdev_sectors_per_block(dev);
  UINT32 sectors = MOUNTCFG_PROBE_LEN / 512u;

  if (spb == 0u || spb > 8u) {
    return FS_AUTO;
  }
  if (sectors < spb) {
    sectors = spb;
  }
  /* ISO 9660 descriptors start at 2048-byte LBA 16 == 512-byte sector 64.
   * A bootable image (El Torito, which is what every install CD and the live
   * ISO are) puts a type 0 "boot record" descriptor first and the primary
   * descriptor one sector behind it, so reading only the first descriptor
   * rejected exactly the media people boot from. Walk the descriptor set the
   * same way iso9660_mount() does: skip the boot record, stop at the
   * terminator or at the first block without the CD001 signature. */
  {
    UINT32 lba;

    for (lba = 16u; lba < 48u; lba++) {
      if (blkdev_read(dev, (UINT64)lba * 4u, 4u, vd) != 0) {
        break;
      }
      if (memcmp(vd + 1, "CD001", 5) != 0) {
        break;
      }
      if (vd[0] == 1u || vd[0] == 2u) {
        return FS_ISO9660;
      }
      if (vd[0] == 255u) {
        break;
      }
    }
  }
  if (blkdev_read(dev, 0, sectors, probe) != 0) {
    return FS_AUTO;
  }
  if (probe[510] == 0x55u && probe[511] == 0xAAu &&
      (memcmp(probe + 54, "FAT", 3) == 0 ||
       memcmp(probe + 82, "FAT", 3) == 0 ||
       (probe[11] == 0u && probe[12] == 2u && probe[16] >= 1u &&
        probe[16] <= 2u))) {
    return FS_FAT;
  }
  if (exfat_probe(dev)) return FS_EXFAT;
  if (probe[0] == 0x53u && probe[1] == 0x56u && probe[2] == 0x4Fu &&
      probe[3] == 0x4Eu) {
    return FS_NOVUSFS; /* "NOVS" little-endian */
  }
  if (ext4_probe(dev) != 0) {
    return FS_EXT4;
  }
  if (ntfs_probe(dev) != 0) {
    return FS_NTFS;
  }
  return FS_AUTO;
}

static vfs_fs_t *free_view(void) {
  UINT32 i;

  for (i = 0; i < MOUNTCFG_SLOTS; i++) {
    if (g_views[i].ctx == NULL) {
      return &g_views[i];
    }
  }
  return NULL;
}

/* Claim one back-end slot of `kind`. Returns 0 and the slot index, or -1
 * when every slot of that kind is in use - reported, because "mount: failed"
 * with no reason leaves the user guessing whether the stick or the system is
 * at fault. */
static int slot_take(cfg_fs_kind_t kind, UINT32 *idx) {
  UINT32 i;

  if (kind <= FS_AUTO || kind > FS_EXFAT || idx == NULL) {
    return -1;
  }
  for (i = 0; i < MOUNTCFG_PER_KIND; i++) {
    if (g_slot_used[kind][i] == 0u) {
      g_slot_used[kind][i] = 1u;
      *idx = i;
      return 0;
    }
  }
  kputs("[MOUNT] no free ");
  kputs(kind_name(kind));
  kputs(" slot\n");
  return -1;
}

static void slot_put(cfg_fs_kind_t kind, UINT32 idx) {
  if (kind > FS_AUTO && kind <= FS_EXFAT && idx < MOUNTCFG_PER_KIND) {
    g_slot_used[kind][idx] = 0u;
  }
}

/* The slot row a mounted view came from. */
static cfg_fs_kind_t kind_of_view(const vfs_fs_t *view) {
  switch (view->kind) {
  case VFS_KIND_NOVUSFS: return FS_NOVUSFS;
  case VFS_KIND_EXT4:    return FS_EXT4;
  case VFS_KIND_NTFS:    return FS_NTFS;
  case VFS_KIND_FAT:     return FS_FAT;
  case VFS_KIND_ISO9660: return FS_ISO9660;
  case VFS_KIND_EXFAT:   return FS_EXFAT;
  default:               return FS_AUTO;
  }
}

/* Detach a view's back end and hand its slot back.
 *
 * The sync comes first: unmount drops the cached blocks, so anything still
 * staged has to reach the medium while the back end can still write. Then the
 * back end is released and the slot returns to the free table, which is what
 * lets the same stick be mounted again after `umount`. */
static void backend_release(vfs_fs_t *view) {
  UINT32        i;
  cfg_fs_kind_t kind;

  if (view == NULL || view->ctx == NULL) {
    return;
  }
  if (view->sync != NULL) {
    (VOID)view->sync(view);
  }
  kind = kind_of_view(view);
  for (i = 0; i < MOUNTCFG_PER_KIND; i++) {
    int hit = 0;

    switch (kind) {
    case FS_NOVUSFS:
      hit = (view->ctx == (void *)&g_novus[i]);
      if (hit) novusfs_unmount(&g_novus[i]);
      break;
    case FS_EXT4:
      hit = (view->ctx == (void *)&g_ext4[i]);
      if (hit) ext4_unmount(&g_ext4[i]);
      break;
    case FS_NTFS:
      hit = (view->ctx == (void *)&g_ntfs[i]);
      if (hit) ntfs_unmount(&g_ntfs[i]);
      break;
    case FS_FAT:
      hit = (view->ctx == (void *)&g_fat[i]);
      if (hit) fat_unmount(&g_fat[i]);
      break;
    case FS_ISO9660:
      hit = (view->ctx == (void *)&g_iso[i]);
      if (hit) iso9660_unmount(&g_iso[i]);
      break;
    case FS_EXFAT:
      /* The node table is one heap block now, so an unmount has to release
       * it; clearing the struct alone would leak it on every unmount. */
      hit = (view->ctx == (void *)&g_exfat[i]);
      if (hit) exfat_unmount(&g_exfat[i]);
      break;
    default:
      break;
    }
    if (hit) {
      slot_put(kind, i);
      return;
    }
  }
}

static int mount_kind(const char *path, blkdev_t *dev, const char *logical,
                      cfg_fs_kind_t kind, int readonly) {
  vfs_fs_t *view = free_view();
  UINT32    slot = 0;

  if (view == NULL || dev == NULL) {
    return -1;
  }
  /* Claim the slot before the back end is initialised into it: writing over
   * a slot another volume still owns would corrupt a live filesystem. */
  if (slot_take(kind, &slot) != 0) {
    return -1;
  }
  switch (kind) {
  case FS_EXFAT:
    if (exfat_mount(view, &g_exfat[slot], dev) != 0) goto mount_failed;
    readonly = 1;
    break;
  case FS_FAT:
    if (fat_mount(&g_fat[slot], dev) != 0) goto mount_failed;
    fat_vfs_init(view, &g_fat[slot]);
    readonly = 1;
    break;
  case FS_ISO9660:
    if (iso9660_mount(&g_iso[slot], dev) != 0) goto mount_failed;
    iso9660_vfs_init(view, &g_iso[slot]);
    readonly = 1;
    break;
  case FS_NOVUSFS:
    if (novusfs_mount(&g_novus[slot], dev) != 0) goto mount_failed;
    vfs_novusfs_init(view, &g_novus[slot]);
    break;
  case FS_EXT4:
    if (ext4_mount(&g_ext4[slot], dev) != 0) goto mount_failed;
    ext4_vfs_init(view, &g_ext4[slot]);
    break;
  case FS_NTFS:
    if (ntfs_mount(&g_ntfs[slot], dev) != 0) goto mount_failed;
    ntfs_vfs_init(view, &g_ntfs[slot]);
    break;
  default:
    goto mount_failed;
  }
  if (vfs_mount_add(path, view, logical, kind_name(kind), readonly) != 0) {
    kputs("[MOUNT] mount point refused: ");
    kputs(path);
    kputs("\n");
    /* The volume is mounted but unreachable: release it instead of holding
     * the slot (and, for NovusFS, its buffers) for the rest of the boot. */
    backend_release(view);
    memset(view, 0, sizeof(*view));
    return -1;
  }
  kputs("[MOUNT] ");
  kputs(path);
  kputs(" -> ");
  kputs(logical);
  kputs(" (");
  kputs(kind_name(kind));
  kputs(readonly != 0 ? ", ro)\n" : ", rw)\n");
  return 0;

mount_failed:
  kputs("[MOUNT] ");
  kputs(kind_name(kind));
  kputs(" cannot mount ");
  kputs(logical != NULL ? logical : "?");
  kputs("\n");
  slot_put(kind, slot);
  memset(view, 0, sizeof(*view));
  return -1;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

static void record_copy(user_mount_t *out, const vfs_mount_t *in) {
  memset(out, 0, sizeof(*out));
  if (in == NULL) {
    return;
  }
  c_copy(out->path, sizeof(out->path), in->path);
  c_copy(out->dev, sizeof(out->dev), in->dev);
  c_copy(out->fstype, sizeof(out->fstype), in->fstype);
  out->active = in->active;
  out->readonly = in->readonly;
}

int mountcfg_apply(void) {
  char text[MOUNTCFG_TEXT_MAX];
  UINT32 i;
  UINT32 ok = 0;

  if (vfs_mount_find_path("/") == NULL &&
      vfs_mount_add("/", vfs_root(), "root", "novusfs", 0) != 0) {
    kputs("[MOUNT] root registration failed\n");
    return -1;
  }
  kputs("[MOUNT] root registered at /\n");
  build_devmap();
  if (read_mounts_text(text, sizeof(text)) < 0) {
    kputs("[MOUNT] ");
    kputs(NVUS_MOUNTS_FILE);
    kputs(" missing or unreadable\n");
    return 0;
  }
  g_entry_count = parse_mounts(text);
  for (i = 0; i < g_entry_count; i++) {
    cfg_entry_t   *e = &g_entries[i];
    blkdev_t      *dev = find_dev(e->dev);
    cfg_fs_kind_t  kind;

    if (dev == NULL || vfs_mount_find_path(e->path) != NULL) {
      continue; /* device absent or already mounted */
    }
    kind = kind_from_name(e->fstype);
    if (kind == FS_AUTO) {
      kind = detect_kind(dev);
    }
    if (kind == FS_AUTO) {
      if (e->dev[0] != '\0') {
        kputs("[MOUNT] no recognised volume on ");
        kputs(e->dev);
        kputs("\n");
      }
      continue;
    }
    /* The live image is the boot root: publishing it read-only prevents a
     * stray write from invalidating the Merkle root of the running system. */
    if (mount_kind(e->path, dev, e->dev, kind,
                   (e->readonly != 0u || c_eq(dev->name, "liveimg")) ? 1 : 0) ==
        0) {
      ok++;
    }
  }
  kputs("[MOUNT] applied ");
  kputs_hex(ok);
  kputs(" volumes\n");
  /* Boot-time self check: a mount is only useful if the shared path walk
   * actually reaches its back end. This is the same resolution nsh uses. */
  for (i = 0; i < VFS_MOUNT_MAX; i++) {
    const vfs_mount_t *m = vfs_mount_at(i);
    vfs_fs_t *resolved = NULL;
    UINT32 ino;

    if (m == NULL || m->active == 0u || c_eq(m->path, "/")) {
      continue;
    }
    ino = vfs_resolve_path(m->path, &resolved);
    if (ino == 0u || resolved != m->fs) {
      kputs("[MOUNT] WARN path resolution failed: ");
      kputs(m->path);
      kputs("\n");
    } else {
      kputs("[MOUNT] path ok: ");
      kputs(m->path);
      kputs("\n");
    }
  }
  return 0;
}

int mountcfg_mount(const char *path, const char *dev, const char *fstype) {
  blkdev_t      *device;
  cfg_fs_kind_t  kind;

  if (!path_allowed(path) || c_eq(path, "/") ||
      vfs_mount_find_path(path) != NULL) {
    kputs("[MOUNT] path is not a free mount point\n");
    return -1;
  }
  device = find_dev(dev);
  if (device == NULL) {
    kputs("[MOUNT] unknown device\n");
    return -1;
  }
  kind = kind_from_name(fstype);
  if (kind == FS_AUTO) {
    kind = detect_kind(device);
  }
  if (kind == FS_AUTO) {
    kputs("[MOUNT] no recognised volume on this device\n");
    return -1;
  }
  return mount_kind(path, device, dev, kind, 0);
}

int mountcfg_umount(const char *path) {
  const vfs_mount_t *m = vfs_mount_find_path(path);
  vfs_fs_t *view;

  if (m == NULL) {
    kputs("[MOUNT] not mounted\n");
    return -1;
  }
  view = m->fs;
  if (vfs_mount_remove(path) != 0) {
    return -1;
  }
  /* The mount is gone, so the back end behind it has no user left: flush it,
   * release it and hand its slot back. Keeping the slot "alive until reboot"
   * (the old behaviour) meant the second mount of the same filesystem type
   * still worked but had to share the table with a volume nobody could reach
   * any more - the third mount of that type failed, so a stick could be
   * plugged in and out only twice per boot. */
  if (view != NULL) {
    UINT32 i;

    backend_release(view);
    for (i = 0; i < MOUNTCFG_SLOTS; i++) {
      if (&g_views[i] == view) {
        memset(&g_views[i], 0, sizeof(g_views[i]));
        break;
      }
    }
  }
  kputs("[MOUNT] umount ok: ");
  kputs(path);
  kputs("\n");
  return 0;
}

UINT32 mountcfg_list(user_mount_t *out, UINT32 cap) {
  UINT32 i;
  UINT32 n = 0;

  if (out == NULL) {
    return 0;
  }
  if (cap > MOUNTCFG_MAX_ENTRIES) {
    cap = MOUNTCFG_MAX_ENTRIES;
  }
  for (i = 0; i < cap; i++) {
    record_copy(&out[i], vfs_mount_at(i));
    if (out[i].active != 0u) {
      n++;
    }
  }
  return n;
}

const char *mountcfg_logical_name(UINT32 index) {
  if (index >= g_devmap_count || g_devmap[index].dev == NULL ||
      g_devmap[index].logical[0] == '\0') {
    return NULL;
  }
  return g_devmap[index].logical;
}
