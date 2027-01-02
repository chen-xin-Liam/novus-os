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
#include "media_event.h"
#include "sched.h"
#include "errno.h"
#include "vfs.h"
#include "nvus_paths.h"
#include "novus/block.h"
#include "novusfs.h"
#include "fat.h"
#include "../fs/exfat/exfat.h"
#include "iso9660.h"
#include "../fs/ext4/ext4.h"
#include "../fs/ntfs/ntfs.h"

#define NOVUS_LAYOUT_WANT_MOUNTS
#include "rootfs_layout.h"

#define MOUNTCFG_SLOTS     VFS_MOUNT_MAX
#define MOUNTCFG_PROBE_LEN 4096u

/* The root layout lists every mount point the system offers; the VFS mount
 * table has to be able to hold all of them at once. */
_Static_assert(sizeof(novus_layout_mounts) / sizeof(novus_layout_mounts[0]) <=
                   VFS_MOUNT_MAX,
               "root layout has more mount points than the VFS mount table");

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
static blkdev_t     *g_devices[MOUNTCFG_SLOTS];

/* One back-end context per mount slot, not per file system kind. The table
 * used to be `fat_fs_t g_fat[2]`, `iso9660_fs_t g_iso[2]`, ... - two mounts of
 * each type for the whole boot. A third USB stick, a third FAT hard disk or a
 * second install CD was then refused with "[MOUNT] no free fat slot" even
 * though a mount point and a view slot were both free, and it stayed refused
 * until one of the two earlier volumes was unmounted. A slot now owns its
 * context, so the only limits are the number of mount points and the VFS
 * mount table - and the compiler checks those two against each other above. */
typedef union {
  fat_fs_t     fat;
  iso9660_fs_t iso;
  novusfs_fs_t novus;
  ext4_fs_t    ext4;
  ntfs_fs_t    ntfs;
  exfat_fs_t   exfat;
} cfg_fs_ctx_t;

static cfg_fs_ctx_t g_ctx[MOUNTCFG_SLOTS];

/* Auto-mount / hot-unplug bookkeeping, one row per view slot. */
static blkdev_t *g_owned_part[MOUNTCFG_SLOTS];
static UINT8      g_auto_mounted[MOUNTCFG_SLOTS];
static UINT8      g_auto_offline[MOUNTCFG_SLOTS];
static UINT64     g_auto_last_sync[MOUNTCFG_SLOTS];
#define MOUNTCFG_POLL_TICKS 20u  /* 200 ms at 100 Hz */
#define MOUNTCFG_SYNC_TICKS 200u /* flush writable removable volumes every 2 s */
#define MOUNTCFG_FAIL_MAX   8u
static blkdev_t  *g_fail_devs[MOUNTCFG_FAIL_MAX];
static UINT32     g_fail_count;
static UINT64     g_poll_last_tick;
static UINT8      g_poll_started;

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

static int usb_name_index(const char *name, UINTN *out) {
  UINTN i = 3;
  UINTN n = 0;

  if (name == NULL || name[0] != 'u' || name[1] != 's' || name[2] != 'b' ||
      name[3] < '0' || name[3] > '9') {
    return 0;
  }
  while (name[i] >= '0' && name[i] <= '9') {
    n = n * 10u + (UINTN)(name[i] - '0');
    if (n >= 100u) {
      return 0;
    }
    i++;
  }
  if (name[i] != '\0') {
    return 0;
  }
  if (out != NULL) {
    *out = n;
  }
  return 1;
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
    g_devmap[i].dev = dev;
    name[0] = '\0';
    /* Every detected device gets a name, not the first two of each class: the
     * old caps (diskN / usbN / cdromN with N < 2) left a third disk unnamed,
     * and an unnamed device cannot be named in the mount table or on the
     * shell's `mount` line at all - it was simply unreachable for the whole
     * boot. The single-digit name also used to be written as '0' + count,
     * which turned the eleventh device of a class into a punctuation mark. */
    if ((dev->flags & BLKDEV_FLAG_USB) != 0u) {
      UINTN idx = 0;

      /* Real USB disks get a logical name from their driver-assigned number
       * (usb00 -> usb0). The old flag-only rule classified a write-protected
       * USB stick as a CD-ROM (cdromN) just because it carried READONLY.
       * Partition views keep an empty logical name; they are mounted through
       * their parent's usbN name. */
      if ((dev->flags & BLKDEV_FLAG_PARTITION) == 0u) {
        if (usb_name_index(dev->name, &idx)) {
          if (idx < 100u) {
            devmap_name(name, "usb", idx);
          }
        } else if (usb < 100u) {
          devmap_name(name, "usb", usb++);
        }
      }
    } else if ((dev->flags & BLKDEV_FLAG_REMOVABLE) != 0u &&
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
  kputs("[MOUNT] no free mount slot\n");
  return NULL;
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

/* Release an unpublished or already-synced view. */
static void backend_release(vfs_fs_t *view) {
  cfg_fs_ctx_t *ctx;
  UINTN         idx;
  cfg_fs_kind_t kind;

  if (view == NULL || view->ctx == NULL) {
    return;
  }
  ctx = (cfg_fs_ctx_t *)view->ctx;
  idx = (UINTN)(ctx - g_ctx);
  if (idx >= MOUNTCFG_SLOTS) {
    return; /* not one of ours; nothing to release */
  }
  kind = kind_of_view(view);
  switch (kind) {
  case FS_NOVUSFS:
    novusfs_unmount(&ctx->novus);
    break;
  case FS_EXT4:
    ext4_unmount(&ctx->ext4);
    break;
  case FS_NTFS:
    ntfs_unmount(&ctx->ntfs);
    break;
  case FS_FAT:
    fat_unmount(&ctx->fat);
    break;
  case FS_ISO9660:
    iso9660_unmount(&ctx->iso);
    break;
  case FS_EXFAT:
    /* The node table is one heap block now, so an unmount has to release
     * it; clearing the struct alone would leak it on every unmount. */
    exfat_unmount(&ctx->exfat);
    break;
  default:
    break;
  }
  memset(ctx, 0, sizeof(*ctx));
  g_devices[idx] = NULL;
  g_auto_mounted[idx] = 0;
  g_auto_offline[idx] = 0;
  g_auto_last_sync[idx] = 0;
}

static int mount_kind(const char *path, blkdev_t *dev, const char *logical,
                      cfg_fs_kind_t kind, int readonly,
                      blkdev_t *owned_part) {
  vfs_fs_t     *view = free_view();
  cfg_fs_ctx_t *ctx;
  UINT32        slot = 0;

  if (view == NULL || dev == NULL) {
    return -1;
  }
  if ((dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0u) {
    return -1;
  }
  if ((dev->flags & BLKDEV_FLAG_READONLY) != 0u) {
    readonly = 1;
  }
  for (UINT32 i = 0; i < MOUNTCFG_SLOTS; i++) {
    if (g_devices[i] == dev) return SVC_EBUSY;
  }
#ifndef NOVUS_HOSTED_BUILD
  if (novusfs_root_persistent() && novusfs_root()->dev == dev) return SVC_EBUSY;
#endif
  /* The slot is the view index, so a volume's back-end context sits right
   * behind the view that publishes it and no per-kind table decides how many
   * volumes of one type can be mounted. */
  slot = (UINT32)(view - g_views);
  ctx = &g_ctx[slot];
  memset(ctx, 0, sizeof(*ctx));
  switch (kind) {
  case FS_EXFAT:
    if (exfat_mount(view, &ctx->exfat, dev) != 0) goto mount_failed;
    /* exFAT is writable when the medium allows it and a valid allocation
     * bitmap was loaded; an explicit ro mount or read-only device still
     * forces the mount table entry read-only. */
    if (view->readonly != 0u) readonly = 1;
    break;
  case FS_FAT:
    if (fat_mount(&ctx->fat, dev) != 0) goto mount_failed;
    fat_vfs_init(view, &ctx->fat);
    if (view->readonly != 0u) readonly = 1;
    break;
  case FS_ISO9660:
    if (iso9660_mount(&ctx->iso, dev) != 0) goto mount_failed;
    iso9660_vfs_init(view, &ctx->iso);
    readonly = 1;
    break;
  case FS_NOVUSFS:
    if (novusfs_mount(&ctx->novus, dev) != 0) goto mount_failed;
    vfs_novusfs_init(view, &ctx->novus);
    break;
  case FS_EXT4:
    if (ext4_mount(&ctx->ext4, dev) != 0) goto mount_failed;
    ext4_vfs_init(view, &ctx->ext4);
    break;
  case FS_NTFS:
    if (ntfs_mount(&ctx->ntfs, dev) != 0) goto mount_failed;
    ntfs_vfs_init(view, &ctx->ntfs);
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
  g_devices[slot] = dev;
  g_owned_part[slot] = owned_part;
  g_auto_mounted[slot] = 0;
  g_auto_offline[slot] = 0;
  g_auto_last_sync[slot] = sched_ticks();
  return 0;

mount_failed:
  kputs("[MOUNT] ");
  kputs(kind_name(kind));
  kputs(" cannot mount ");
  kputs(logical != NULL ? logical : "?");
  kputs("\n");
  memset(ctx, 0, sizeof(*ctx));
  memset(view, 0, sizeof(*view));
  return -1;
}

/* ------------------------------------------------------------------ */
/* Hotplug auto-mount, unplug protection and periodic flush            */
/* ------------------------------------------------------------------ */

static UINT32 le32_at(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT64 le64_at(const UINT8 *p) {
  return (UINT64)le32_at(p) | ((UINT64)le32_at(p + 4) << 32);
}

static void mount_emit(UINT32 kind, UINT32 reason, const char *path,
                       const char *dev, const char *fstype, int readonly,
                       int busy) {
  media_event_t ev;

  memset(&ev, 0, sizeof(ev));
  ev.kind = kind;
  ev.reason = reason;
  ev.readonly = (UINT8)(readonly != 0);
  ev.busy = (UINT8)(busy != 0);
  c_copy(ev.path, sizeof(ev.path), path);
  c_copy(ev.dev, sizeof(ev.dev), dev);
  c_copy(ev.fstype, sizeof(ev.fstype), fstype);
  media_event_push(&ev);
}

static int fail_seen(blkdev_t *dev) {
  UINT32 i;

  for (i = 0; i < g_fail_count; i++) {
    if (g_fail_devs[i] == dev) {
      return 1;
    }
  }
  return 0;
}

static void fail_clear(blkdev_t *dev) {
  UINT32 i;
  UINT32 j;

  for (i = 0; i < g_fail_count; i++) {
    if (g_fail_devs[i] == dev) {
      for (j = i; j + 1u < g_fail_count; j++) {
        g_fail_devs[j] = g_fail_devs[j + 1u];
      }
      g_fail_count--;
      return;
    }
  }
}

static void fail_mark(blkdev_t *dev) {
  if (dev == NULL || fail_seen(dev)) {
    return;
  }
  if (g_fail_count >= MOUNTCFG_FAIL_MAX) {
    fail_clear(g_fail_devs[0]);
  }
  g_fail_devs[g_fail_count++] = dev;
}

static void fail_prune(void) {
  UINT32 i = 0;

  while (i < g_fail_count) {
    if (!blkdev_registered(g_fail_devs[i])) {
      fail_clear(g_fail_devs[i]);
    } else {
      i++;
    }
  }
}

static int dev_in_use(blkdev_t *dev) {
  UINT32 i;

  for (i = 0; i < MOUNTCFG_SLOTS; i++) {
    blkdev_t *d = g_devices[i];

    if (d == NULL) {
      continue;
    }
    if (d == dev) {
      return 1;
    }
    if ((d->flags & BLKDEV_FLAG_PARTITION) != 0u &&
        blkdev_partition_parent(d) == dev) {
      return 1;
    }
  }
  return 0;
}

static int media_path_for(const char *logical, char *out, UINTN cap) {
  UINTN i;
  UINTN n = 0;

  if (logical == NULL) {
    return 0;
  }
  if (logical[0] == 'u' && logical[1] == 's' && logical[2] == 'b') {
    const char *base = "/media/usb";
    for (i = 3; logical[i] >= '0' && logical[i] <= '9'; i++) {
      n = n * 10u + (UINTN)(logical[i] - '0');
      if (n > 99u) return 0;
    }
    if (i == 3 || logical[i] != '\0' || n >= 4u) {
      return 0;
    }
    c_copy(out, cap, base);
    i = c_len(out, cap);
    if (n >= 10u) {
      if (i + 2u >= cap) return 0;
      out[i++] = (char)('0' + (n / 10u));
    }
    if (i + 2u >= cap) return 0;
    out[i++] = (char)('0' + (n % 10u));
    out[i] = '\0';
    return 1;
  }
  if (logical[0] == 'c' && logical[1] == 'd' && logical[2] == 'r' &&
      logical[3] == 'o' && logical[4] == 'm') {
    for (i = 5; logical[i] >= '0' && logical[i] <= '9'; i++) {
      n = n * 10u + (UINTN)(logical[i] - '0');
      if (n > 99u) return 0;
    }
    if (i == 5 || logical[i] != '\0' || n >= 2u) {
      return 0;
    }
    c_copy(out, cap, "/media/cdrom");
    i = c_len(out, cap);
    if (i + 2u >= cap) return 0;
    out[i++] = (char)('0' + (n % 10u));
    out[i] = '\0';
    return 1;
  }
  return 0;
}

static int part_name(char *out, UINTN cap, const char *disk, UINT32 number) {
  UINTN n = 0;

  if (disk == NULL || number == 0u) {
    return -1;
  }
  while (disk[n] != '\0' && n + 4u < cap && n < 12u) {
    out[n] = disk[n];
    n++;
  }
  if (disk[n] != '\0') {
    return -1;
  }
  out[n++] = 'p';
  if (number >= 10u) {
    if (n + 3u >= cap) return -1;
    out[n++] = (char)('0' + (number / 10u) % 10u);
  }
  if (n + 2u >= cap) {
    return -1;
  }
  out[n++] = (char)('0' + (number % 10u));
  out[n] = '\0';
  return 0;
}

static blkdev_t *probe_partition(blkdev_t *disk, UINT64 first_sector,
                                 UINT64 sector_count, UINT32 number,
                                 cfg_fs_kind_t *kind_out) {
  char       name[16];
  blkdev_t  *part;
  cfg_fs_kind_t kind;

  if (disk == NULL || sector_count == 0u ||
      first_sector > disk->sector_count ||
      sector_count > disk->sector_count - first_sector ||
      part_name(name, sizeof(name), disk->name, number) != 0) {
    return NULL;
  }
  part = blkdev_partition_init(name, disk, first_sector, sector_count);
  if (part == NULL) {
    return NULL;
  }
  kind = detect_kind(part);
  if (kind == FS_AUTO) {
    (void)blkdev_release(part);
    return NULL;
  }
  if (kind_out != NULL) {
    *kind_out = kind;
  }
  return part;
}

static blkdev_t *gpt_probe_partitions(blkdev_t *disk, UINT32 spb,
                                      cfg_fs_kind_t *kind_out) {
  UINT8  hdr[512];
  UINT8  secbuf[512];
  UINT8  pair[1024];
  UINT64 entries_lba;
  UINT32 count;
  UINT32 entry_size;
  UINT32 i;
  UINT64 units;

  /* GPT header sits at logical block 1. */
  if (blkdev_read(disk, (UINT64)spb, 1, hdr) != 0 ||
      memcmp(hdr, "EFI PART", 8) != 0) {
    return NULL;
  }
  entries_lba = le64_at(hdr + 72);
  count = le32_at(hdr + 80);
  entry_size = le32_at(hdr + 84);
  if (count == 0u || entry_size < 128u || entry_size > 512u) {
    return NULL;
  }
  if (count > 16u) {
    count = 16u;
  }
  units = disk->sector_count / (UINT64)spb;
  for (i = 0; i < count; i++) {
    UINT64 off = (UINT64)i * entry_size;
    UINT64 sec = entries_lba * (UINT64)spb + off / 512u;
    UINT32 inoff = (UINT32)(off % 512u);
    const UINT8 *ep;
    UINT64 first_lba;
    UINT64 last_lba;
    UINT64 nblocks;
    blkdev_t *part;
    UINT32 k;
    int nonzero = 0;

    if (inoff + entry_size > sizeof(secbuf)) {
      if (blkdev_read(disk, sec, 2, pair) != 0) {
        continue;
      }
      ep = pair + inoff;
    } else {
      if (blkdev_read(disk, sec, 1, secbuf) != 0) {
        continue;
      }
      ep = secbuf + inoff;
    }
    for (k = 0; k < 16u; k++) {
      if (ep[k] != 0u) {
        nonzero = 1;
        break;
      }
    }
    if (!nonzero) {
      continue;
    }
    first_lba = le64_at(ep + 32);
    last_lba = le64_at(ep + 40);
    if (last_lba < first_lba || first_lba >= units) {
      continue;
    }
    nblocks = last_lba - first_lba + 1u;
    if (nblocks > units - first_lba) {
      nblocks = units - first_lba;
    }
    part = probe_partition(disk, first_lba * (UINT64)spb,
                           nblocks * (UINT64)spb, i + 1u, kind_out);
    if (part != NULL) {
      return part;
    }
  }
  return NULL;
}

/* Try the partition table of a whole USB disk when no file system starts at
 * sector 0. FAT has no partition walker of its own, so without this a
 * normally formatted stick (MBR or GPT with one FAT partition) was
 * unrecognisable and never auto-mounted. */
static blkdev_t *auto_probe_partitions(blkdev_t *disk,
                                       cfg_fs_kind_t *kind_out) {
  UINT8  mbr[512];
  UINT32 spb = blkdev_sectors_per_block(disk);
  UINT32 i;
  int protective = 0;

  if (disk == NULL || spb == 0u || spb > 8u ||
      blkdev_read(disk, 0, 1, mbr) != 0) {
    return NULL;
  }
  if (mbr[510] != 0x55u || mbr[511] != 0xAAu) {
    return NULL;
  }
  for (i = 0; i < 4u; i++) {
    if (mbr[446u + i * 16u + 4u] == 0xEEu) {
      protective = 1;
      break;
    }
  }
  if (protective) {
    blkdev_t *part = gpt_probe_partitions(disk, spb, kind_out);

    if (part != NULL) {
      return part;
    }
  }
  for (i = 0; i < 4u; i++) {
    const UINT8 *e = mbr + 446u + i * 16u;
    UINT32 type = e[4];
    UINT32 first;
    UINT32 count;
    blkdev_t *part;

    if (type == 0u || type == 0xEEu) {
      continue;
    }
    first = le32_at(e + 8);
    count = le32_at(e + 12);
    if (first == 0u || count == 0u) {
      continue;
    }
    part = probe_partition(disk, (UINT64)first * (UINT64)spb,
                           (UINT64)count * (UINT64)spb, i + 1u, kind_out);
    if (part != NULL) {
      return part;
    }
  }
  return NULL;
}

static int auto_mount_device(blkdev_t *dev) {
  const char *logical = NULL;
  char        path[64];
  blkdev_t   *mount_dev = dev;
  blkdev_t   *owned = NULL;
  cfg_fs_kind_t kind;
  const vfs_mount_t *row;
  UINT32 i;
  UINT32 slot = MOUNTCFG_SLOTS;
  int        ro;
  int        rc;
  int        has_view = 0;

  if (dev == NULL || internal_dev(dev->name) ||
      (dev->flags & BLKDEV_FLAG_PARTITION) != 0u ||
      (dev->flags & BLKDEV_FLAG_BOOT_ONLY) != 0u ||
      (dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0u ||
      (dev->flags & (BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB)) == 0u) {
    return 0;
  }
  if (dev_in_use(dev) || fail_seen(dev)) {
    return 0;
  }
  for (i = 0; i < g_devmap_count; i++) {
    if (g_devmap[i].dev == dev && g_devmap[i].logical[0] != '\0') {
      logical = g_devmap[i].logical;
      break;
    }
  }
  if (logical == NULL || !media_path_for(logical, path, sizeof(path))) {
    return 0;
  }
  if (vfs_mount_find_path(path) != NULL) {
    mount_emit(MEDIA_EVT_FAILED, MEDIA_REASON_NO_POINT, path, dev->name,
               "", 1, 0);
    fail_mark(dev);
    return 0;
  }
  for (i = 0; i < MOUNTCFG_SLOTS; i++) {
    if (g_views[i].ctx == NULL) {
      has_view = 1;
      break;
    }
  }
  if (!has_view) {
    mount_emit(MEDIA_EVT_FAILED, MEDIA_REASON_NO_SLOT, path, dev->name,
               "", 1, 0);
    fail_mark(dev);
    return 0;
  }
  kind = detect_kind(dev);
  if (kind == FS_AUTO) {
    owned = auto_probe_partitions(dev, &kind);
    if (owned != NULL) {
      mount_dev = owned;
    }
  }
  if (kind == FS_AUTO) {
    mount_emit(MEDIA_EVT_FAILED, MEDIA_REASON_UNRECOGNISED, path, dev->name,
               "", 1, 0);
    fail_mark(dev);
    return 0;
  }
  ro = ((dev->flags & BLKDEV_FLAG_READONLY) != 0u) ? 1 : 0;
  rc = mount_kind(path, mount_dev, logical, kind, ro, owned);
  if (rc != 0) {
    if (owned != NULL) {
      (void)blkdev_release(owned);
    }
    mount_emit(MEDIA_EVT_FAILED, MEDIA_REASON_MOUNT_FAIL, path, dev->name,
               kind_name(kind), 1, 0);
    fail_mark(dev);
    return 0;
  }
  row = vfs_mount_find_path(path);
  if (row != NULL) {
    for (i = 0; i < MOUNTCFG_SLOTS; i++) {
      if (&g_views[i] == row->fs) {
        slot = i;
        break;
      }
    }
  }
  if (slot < MOUNTCFG_SLOTS) {
    g_auto_mounted[slot] = 1;
    g_auto_offline[slot] = 0;
    g_auto_last_sync[slot] = sched_ticks();
  }
  fail_clear(dev);
  mount_emit(MEDIA_EVT_MOUNTED, 0, path, logical, kind_name(kind),
             row != NULL ? row->readonly : ro, 0);
  kputs("[MOUNT] auto-mounted ");
  kputs(path);
  kputs(" -> ");
  kputs(logical);
  kputs((row != NULL ? row->readonly : ro) != 0 ? " (ro)\n" : " (rw)\n");
  return 1;
}

static void handle_gone_mounts(void) {
  UINT32 slot;

  for (slot = 0; slot < MOUNTCFG_SLOTS; slot++) {
    vfs_fs_t *view = &g_views[slot];
    const vfs_mount_t *m = NULL;
    blkdev_t *dev;
    blkdev_t *base;
    char      p[64];
    char      d[16];
    char      ft[12];
    int       ro;
    UINT32    i;
    int       gone;

    if (view->ctx == NULL) {
      continue;
    }
    for (i = 0; i < VFS_MOUNT_MAX; i++) {
      const vfs_mount_t *cand = vfs_mount_at(i);

      if (cand != NULL && cand->active != 0u && cand->fs == view) {
        m = cand;
        break;
      }
    }
    if (m == NULL) {
      if (g_owned_part[slot] != NULL) {
        (void)blkdev_release(g_owned_part[slot]);
      }
      backend_release(view);
      memset(view, 0, sizeof(*view));
      g_owned_part[slot] = NULL;
      continue;
    }
    dev = g_devices[slot];
    if (dev == NULL) {
      continue;
    }
    base = dev;
    if ((dev->flags & BLKDEV_FLAG_PARTITION) != 0u) {
      blkdev_t *parent = blkdev_partition_parent(dev);

      if (parent != NULL) {
        base = parent;
      }
    }
    gone = ((base->flags & BLKDEV_FLAG_MEDIA_GONE) != 0u) ||
           !blkdev_registered(base) || !blkdev_registered(dev);
    if (!gone) {
      continue;
    }
    if (sched_fs_busy(view, 0)) {
      if (g_auto_offline[slot] == 0u) {
        (void)vfs_mount_mark_ro(m->path);
        g_auto_offline[slot] = 1;
        mount_emit(MEDIA_EVT_REMOVED, 0, m->path, m->dev, m->fstype, 1, 1);
      }
      continue;
    }
    if (g_auto_offline[slot] == 0u) {
      (void)vfs_mount_mark_ro(m->path);
    }
    c_copy(p, sizeof(p), m->path);
    c_copy(d, sizeof(d), m->dev);
    c_copy(ft, sizeof(ft), m->fstype);
    ro = m->readonly;
    (void)vfs_mount_remove(p);
    backend_release(view);
    memset(view, 0, sizeof(*view));
    if (g_owned_part[slot] != NULL) {
      (void)blkdev_release(g_owned_part[slot]);
      g_owned_part[slot] = NULL;
    }
    g_auto_mounted[slot] = 0;
    g_auto_offline[slot] = 0;
    g_auto_last_sync[slot] = 0;
    mount_emit(MEDIA_EVT_REMOVED, 0, p, d, ft, ro, 0);
  }
}

static void reap_gone_devices(void) {
  UINTN i = 0;

  while (i < blkdev_count()) {
    blkdev_t *dev = blkdev_get_at(i);

    if (dev != NULL && (dev->flags & BLKDEV_FLAG_MEDIA_GONE) != 0u &&
        !dev_in_use(dev)) {
      fail_clear(dev);
      if (blkdev_release(dev) == 0) {
        continue; /* table shifted left; revisit same index */
      }
    }
    i++;
  }
}

static void sync_removable_mounts(UINT64 now) {
  UINT32 slot;

  for (slot = 0; slot < MOUNTCFG_SLOTS; slot++) {
    blkdev_t *dev;
    blkdev_t *base;
    const vfs_mount_t *m = NULL;
    UINT32 i;

    if (g_views[slot].ctx == NULL) {
      continue;
    }
    dev = g_devices[slot];
    if (dev == NULL) {
      continue;
    }
    base = dev;
    if ((dev->flags & BLKDEV_FLAG_PARTITION) != 0u) {
      blkdev_t *parent = blkdev_partition_parent(dev);

      if (parent != NULL) {
        base = parent;
      }
    }
    if ((base->flags & (BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_USB)) == 0u) {
      continue;
    }
    for (i = 0; i < VFS_MOUNT_MAX; i++) {
      const vfs_mount_t *cand = vfs_mount_at(i);

      if (cand != NULL && cand->active != 0u && cand->fs == &g_views[slot]) {
        m = cand;
        break;
      }
    }
    if (m == NULL || m->readonly != 0u) {
      continue;
    }
    if (now - g_auto_last_sync[slot] < MOUNTCFG_SYNC_TICKS) {
      continue;
    }
    g_auto_last_sync[slot] = now;
    if (g_views[slot].sync != NULL && g_views[slot].sync(&g_views[slot]) != 0) {
      kputs("[MOUNT] periodic sync failed: ");
      kputs(m->path);
      kputs("\n");
    }
  }
}

void mountcfg_poll(void) {
  UINT64 now = sched_ticks();
  UINTN i;

  if (g_poll_started && now - g_poll_last_tick < MOUNTCFG_POLL_TICKS) {
    return;
  }
  g_poll_last_tick = now;
  g_poll_started = 1;
  fail_prune();
  build_devmap();
  handle_gone_mounts();
  for (i = 0; i < blkdev_count(); i++) {
    (void)auto_mount_device(blkdev_get_at(i));
  }
  reap_gone_devices();
  sync_removable_mounts(now);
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

  media_event_reset();
  g_poll_started = 0;
  g_poll_last_tick = 0;
  g_fail_count = 0;
  memset(g_owned_part, 0, sizeof(g_owned_part));
  memset(g_auto_mounted, 0, sizeof(g_auto_mounted));
  memset(g_auto_offline, 0, sizeof(g_auto_offline));
  memset(g_auto_last_sync, 0, sizeof(g_auto_last_sync));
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
                   (e->readonly != 0u || c_eq(dev->name, "liveimg")) ? 1 : 0,
                   NULL) == 0) {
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
  int            rc;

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
  rc = mount_kind(path, device, dev, kind, 0, NULL);
  if (rc == 0) {
    const vfs_mount_t *m = vfs_mount_find_path(path);

    fail_clear(device);
    if ((device->flags & BLKDEV_FLAG_PARTITION) != 0u) {
      fail_clear(blkdev_partition_parent(device));
    }
    mount_emit(MEDIA_EVT_MOUNTED, 0, path,
               m != NULL ? m->dev : dev,
               m != NULL ? m->fstype : kind_name(kind),
               m != NULL ? m->readonly : 0, 0);
  }
  return rc;
}

int mountcfg_umount(const char *path) {
  const vfs_mount_t *m = vfs_mount_find_path(path);
  vfs_fs_t *view;
  char      e_path[64];
  char      e_dev[16];
  char      e_fstype[12];
  int       e_ro = 0;
  UINT32    slot = MOUNTCFG_SLOTS;
  UINT32    i;
  blkdev_t *e_base = NULL;

  if (m == NULL || c_eq(path, "/")) return -1;
  view = m->fs;
  c_copy(e_path, sizeof(e_path), m->path);
  c_copy(e_dev, sizeof(e_dev), m->dev);
  c_copy(e_fstype, sizeof(e_fstype), m->fstype);
  e_ro = m->readonly;
  for (i = 0; i < MOUNTCFG_SLOTS; i++) {
    if (&g_views[i] == view) {
      slot = i;
      break;
    }
  }
  if (slot < MOUNTCFG_SLOTS) {
    e_base = g_devices[slot];
    if (e_base != NULL &&
        (e_base->flags & BLKDEV_FLAG_PARTITION) != 0u) {
      blkdev_t *parent = blkdev_partition_parent(e_base);

      if (parent != NULL) {
        e_base = parent;
      }
    }
  }
  if (view != NULL && sched_fs_busy(view, 0)) return SVC_EBUSY;
  if (view != NULL && view->sync != NULL && view->sync(view) != 0) return SVC_EIO;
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
    backend_release(view);
    for (i = 0; i < MOUNTCFG_SLOTS; i++) {
      if (&g_views[i] == view) {
        memset(&g_views[i], 0, sizeof(g_views[i]));
        break;
      }
    }
  }
  if (slot < MOUNTCFG_SLOTS && g_owned_part[slot] != NULL) {
    (void)blkdev_release(g_owned_part[slot]);
    g_owned_part[slot] = NULL;
  }
  if (slot < MOUNTCFG_SLOTS) {
    g_auto_mounted[slot] = 0;
    g_auto_offline[slot] = 0;
    g_auto_last_sync[slot] = 0;
  }
  /* A user-requested unmount must stay unmounted: without this the periodic
   * auto-mount scan would mount the same stick again 200 ms later. The
   * suppression clears as soon as the device is pulled (reaped) or mounted
   * again explicitly. */
  if (e_base != NULL) {
    fail_mark(e_base);
  }
  mount_emit(MEDIA_EVT_UNMOUNTED, 0, e_path, e_dev, e_fstype, e_ro, 0);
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
