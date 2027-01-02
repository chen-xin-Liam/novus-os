#include "../kernel/errno.h"
/*
 * Host-side check for the back-end slots behind the mount table.
 *
 * kernel/mountcfg.c hands every mounted volume its own back-end context, and
 * used to hand out a fixed per-kind slot (g_fat[2], g_ext4[2], ...) that was
 * never returned: the counters only ever grew. Consequences, all reachable
 * from the shell:
 *
 *   - `mount /media/usb0 usb0 fat`, `umount /media/usb0`, then mounting the
 *     same stick again worked once more and then failed for the rest of the
 *     boot - two contexts per filesystem type, no reuse. A stick could be
 *     plugged in and out twice, and then nothing of that type mounted again
 *     until reboot;
 *   - a third volume of the same type could not be mounted at all while the
 *     first two were busy, even with free mount points: "[MOUNT] no free fat
 *     slot". The disk machine this test builds has four hard disks and three
 *     sticks, so that limit hit on an ordinary machine;
 *   - the volume behind an `umount` was never detached, so its cached blocks
 *     were never flushed or released either;
 *   - and running out of slots came back as a bare -1, so `mount` said
 *     "failed" with no hint whether the media or the system was at fault.
 *
 * A slot now carries one context of whatever type the volume is, so the only
 * ceiling is the mount-point table (checked here with seven volumes at once).
 *
 * The real kernel/mountcfg.c and fs/vfs_mount.c are compiled here; only the
 * block layer and the five back ends are stubbed, and the stubs record
 * whether the volume was really released on umount.
 */
#include <stdio.h>
#include <string.h>
#include "kernel.h"
#include "novus/block.h"
#include "vfs.h"
#include "vfs_mount.h"
#include "mountcfg.h"
#include "fat.h"
#include "iso9660.h"
#include "ntfs.h"
#include "ext4.h"
#include "exfat/exfat.h"

static int checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* ------------------------------------------------------------------ */
/* Captured kernel log, so "no free fat slot" is an assertion          */
/* ------------------------------------------------------------------ */

static char   g_log[8192];
static size_t g_log_len;

static void log_reset(void) {
  g_log_len = 0;
  g_log[0] = '\0';
}

void kputs(const char *s) {
  size_t n = (s != NULL) ? strlen(s) : 0u;

  if (g_log_len + n + 1u >= sizeof(g_log)) {
    n = sizeof(g_log) - g_log_len - 1u;
  }
  if (n > 0u) {
    memcpy(g_log + g_log_len, s, n);
    g_log_len += n;
    g_log[g_log_len] = '\0';
  }
}

void kputs_dec(UINT64 v) {
  char b[24];
  snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
  kputs(b);
}

void kputs_hex(UINT64 v) {
  char b[24];
  snprintf(b, sizeof(b), "%llx", (unsigned long long)v);
  kputs(b);
}

static int log_has(const char *needle) {
  return strstr(g_log, needle) != NULL;
}

/* ------------------------------------------------------------------ */
/* Block layer                                                         */
/* ------------------------------------------------------------------ */

static blkdev_t g_usb0;
static blkdev_t g_usb1;
static blkdev_t g_disk0;

/* A machine with more devices than the old logical-name table could describe:
 * four disks, three sticks, two CD drives, plus the two devices that must not
 * be named at all (the in-memory ramdisk and the firmware-owned boot disk). */
static blkdev_t g_disk1;
static blkdev_t g_disk2;
static blkdev_t g_disk3;
static blkdev_t g_usb2;
static blkdev_t g_cdrom0;
static blkdev_t g_cdrom1;
static blkdev_t g_ramdisk;
static blkdev_t g_uefi;
static blkdev_t *g_devtab[11];
static UINTN     g_devtab_n;
static int       g_devtab_on;

/* A synthetic bootable ISO 9660 image: what every install CD and the live
 * ISO look like on the medium. LBA 16 is the El Torito boot record (type 0),
 * the primary volume descriptor is at LBA 17 and the terminator at LBA 18. */
#define ISO_IMG_LBAS 24u
static UINT8 g_iso_img[ISO_IMG_LBAS * 2048u];
static int   g_iso_img_on;

static void iso_img_reset(void) {
  memset(g_iso_img, 0, sizeof(g_iso_img));
  g_iso_img[16u * 2048u + 0u] = 0u;          /* boot record */
  memcpy(g_iso_img + 16u * 2048u + 1u, "CD001", 5);
  g_iso_img[16u * 2048u + 6u] = 1u;
  g_iso_img[17u * 2048u + 0u] = 1u;          /* primary descriptor */
  memcpy(g_iso_img + 17u * 2048u + 1u, "CD001", 5);
  g_iso_img[17u * 2048u + 6u] = 1u;
  g_iso_img[18u * 2048u + 0u] = 255u;        /* terminator */
  memcpy(g_iso_img + 18u * 2048u + 1u, "CD001", 5);
  g_iso_img[18u * 2048u + 6u] = 1u;
}

static void dev_init(blkdev_t *d, const char *name) {
  memset(d, 0, sizeof(*d));
  d->name = name;
  d->sector_count = 4096u;
  d->block_size = 512u;
}

static int dev_read_stub(void *ctx, UINT64 sector, UINTN count, void *buf) {
  UINT8 *out = (UINT8 *)buf;
  UINTN  i;

  (void)ctx;
  if (out == NULL) {
    return 0;
  }
  memset(out, 0, count * 512u);
  if (g_iso_img_on) {
    for (i = 0; i < count; i++) {
      UINT64 off = (sector + i) * 512u;

      if (off + 512u > (UINT64)sizeof(g_iso_img)) {
        break;
      }
      memcpy(out + i * 512u, g_iso_img + off, 512u);
    }
  }
  return 0;
}

blkdev_t *blkdev_get_by_name(const char *name) {
  if (name == NULL) {
    return NULL;
  }
  if (strcmp(name, "usb0") == 0) return &g_usb0;
  if (strcmp(name, "usb1") == 0) return &g_usb1;
  if (strcmp(name, "disk0") == 0) return &g_disk0;
  return NULL;
}

UINTN blkdev_count(void) { return g_devtab_on != 0 ? g_devtab_n : 0u; }

blkdev_t *blkdev_get_at(UINTN index) {
  if (g_devtab_on == 0 || index >= g_devtab_n) {
    return NULL;
  }
  return g_devtab[index];
}

int blkdev_registered(const blkdev_t *dev) {
  UINTN i;

  if (g_devtab_on == 0) {
    return 0;
  }
  for (i = 0; i < g_devtab_n; i++) {
    if (g_devtab[i] == dev) {
      return 1;
    }
  }
  return 0;
}

blkdev_t *blkdev_partition_init(const char *name, blkdev_t *parent,
                                UINT64 first_sector, UINT64 sector_count) {
  (void)name;
  (void)parent;
  (void)first_sector;
  (void)sector_count;
  return NULL;
}

blkdev_t *blkdev_partition_parent(const blkdev_t *dev) {
  (void)dev;
  return NULL;
}

int blkdev_release(blkdev_t *dev) {
  (void)dev;
  return -1;
}

static UINT64 g_fake_ticks;
UINT64 sched_ticks(void) { return g_fake_ticks++; }

int blkdev_read(blkdev_t *dev, UINT64 sector, UINTN count, void *buf) {
  (void)dev;
  return dev_read_stub(NULL, sector, count, buf);
}

int blkdev_write(blkdev_t *dev, UINT64 sector, UINTN count, const void *buf) {
  (void)dev;
  (void)sector;
  (void)count;
  (void)buf;
  return 0;
}

/* ------------------------------------------------------------------ */
/* VFS root the mount table resolves against                           */
/* ------------------------------------------------------------------ */

static UINT32 root_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  (void)fs;
  (void)dir;
  (void)name;
  return 0u;
}

static INT64 root_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf,
                       UINT32 len) {
  (void)fs;
  (void)ino;
  (void)off;
  (void)buf;
  (void)len;
  return -1;
}

static int root_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  (void)fs;
  (void)ino;
  (void)size;
  (void)mode;
  return -1;
}

static vfs_fs_t g_root;

vfs_fs_t *vfs_root(void) {
  return &g_root;
}

UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  (void)fs;
  (void)path;
  return 0u;
}

int vfs_dir_entry_count(vfs_fs_t *fs, UINT32 ino, UINT32 *count) {
  (void)fs;
  (void)ino;
  if (count != NULL) {
    *count = 0u;
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Back ends (stubs that only record what the mount table asked of    */
/* them)                                                              */
/* ------------------------------------------------------------------ */

static int fat_mounts, fat_unmounts;
static int fat_mount_result;          /* 0 = success */
static int iso_mounts, iso_unmounts;
static int novus_mounts, novus_unmounts;
static int sync_error;
static vfs_fs_t *busy_view;
int sched_fs_busy(const struct vfs_fs *fs, UINT32 ino) {
  return ino == 0 && fs == busy_view;
}

static int novus_syncs;
static int novus_mount_result;
static int ext4_mounts, ext4_unmounts;
static int ntfs_mounts, ntfs_unmounts;
static int exfat_mounts;

int fat_mount(fat_fs_t *fs, blkdev_t *dev) {
  fat_mounts++;
  if (fat_mount_result != 0) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  return 0;
}

void fat_unmount(fat_fs_t *fs) {
  fat_unmounts++;
  if (fs != NULL) {
    fs->mounted = 0u;
    fs->dev = NULL;
  }
}

void fat_vfs_init(vfs_fs_t *view, fat_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_FAT;
  view->ctx = fs;
  view->root = 0u;
  view->readonly = 1u;
}

int iso9660_mount(iso9660_fs_t *fs, blkdev_t *dev) {
  iso_mounts++;
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  return 0;
}

void iso9660_unmount(iso9660_fs_t *fs) {
  iso_unmounts++;
  if (fs != NULL) {
    fs->mounted = 0u;
    fs->dev = NULL;
  }
}

void iso9660_vfs_init(vfs_fs_t *view, iso9660_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_ISO9660;
  view->ctx = fs;
  view->root = 0u;
  view->readonly = 1u;
}

static int novus_sync(vfs_fs_t *fs) {
  (void)fs;
  novus_syncs++;
  return sync_error;
}

int novusfs_mount(novusfs_fs_t *fs, blkdev_t *dev) {
  novus_mounts++;
  if (novus_mount_result != 0) {
    return -1;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1;
  fs->wal_bytes = 64u * 4096u;
  return 0;
}

void novusfs_unmount(novusfs_fs_t *fs) {
  novus_unmounts++;
  if (fs != NULL) {
    memset(fs, 0, sizeof(*fs));
  }
}

void vfs_novusfs_init(vfs_fs_t *view, novusfs_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_NOVUSFS;
  view->ctx = fs;
  view->root = 1u;
  view->persistent = 1u;
  view->sync = novus_sync;
}

int ext4_probe(blkdev_t *dev) { (void)dev; return 0; }

int ext4_mount(ext4_fs_t *fs, blkdev_t *dev) {
  ext4_mounts++;
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1;
  return 0;
}

void ext4_unmount(ext4_fs_t *fs) {
  ext4_unmounts++;
  if (fs != NULL) {
    fs->mounted = 0;
  }
}

void ext4_vfs_init(vfs_fs_t *view, ext4_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_EXT4;
  view->ctx = fs;
  view->root = 2u;
}

int ntfs_probe(blkdev_t *dev) { (void)dev; return 0; }

int ntfs_mount(ntfs_fs_t *fs, blkdev_t *dev) {
  ntfs_mounts++;
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->mounted = 1u;
  return 0;
}

void ntfs_unmount(ntfs_fs_t *fs) {
  ntfs_unmounts++;
  if (fs != NULL) {
    fs->mounted = 0u;
  }
}

void ntfs_vfs_init(vfs_fs_t *view, ntfs_fs_t *fs) {
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_NTFS;
  view->ctx = fs;
  view->root = 5u;
}

int exfat_probe(blkdev_t *dev) { (void)dev; return 0; }

int exfat_mount(vfs_fs_t *view, exfat_fs_t *fs, blkdev_t *dev) {
  exfat_mounts++;
  memset(fs, 0, sizeof(*fs));
  fs->dev = dev;
  fs->used = 1;
  memset(view, 0, sizeof(*view));
  view->kind = VFS_KIND_EXFAT;
  view->ctx = fs;
  view->root = 0u;
  view->readonly = 1u;
  return 0;
}

void exfat_unmount(exfat_fs_t *fs) { memset(fs, 0, sizeof(*fs)); }

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static const vfs_mount_t *mount_at(const char *path) {
  return vfs_mount_find_path(path);
}

static void reset_all(void) {
  /* The mount table has no public "clear" entry; each test umounts what it
   * mounted, so only the counters and the log need resetting. */
  log_reset();
}

int main(void) {
  dev_init(&g_usb0, "usb0");
  dev_init(&g_usb1, "usb1");
  dev_init(&g_disk0, "disk0");
  g_usb0.read = dev_read_stub;
  g_usb1.read = dev_read_stub;
  g_disk0.read = dev_read_stub;
  /* The devices of the wide machine. Their physical names are deliberately
   * not "diskN": on real hardware they are ahciN / atapiN / etc., so the
   * logical name the mount table hands out is the only name a user can type.
   * The table itself stays off until section 12, so every earlier section
   * keeps mounting by explicit name only. */
  dev_init(&g_disk1, "ahci1");
  dev_init(&g_disk2, "ahci2");
  dev_init(&g_disk3, "ahci3");
  dev_init(&g_usb2, "usbdisk2");
  dev_init(&g_cdrom0, "atapi0");
  dev_init(&g_cdrom1, "atapi1");
  dev_init(&g_ramdisk, "ramdisk0");
  dev_init(&g_uefi, "uefi0");
  g_usb0.flags |= BLKDEV_FLAG_REMOVABLE;
  g_usb1.flags |= BLKDEV_FLAG_REMOVABLE;
  g_usb2.flags |= BLKDEV_FLAG_REMOVABLE;
  g_cdrom0.flags |= BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_READONLY;
  g_cdrom1.flags |= BLKDEV_FLAG_REMOVABLE | BLKDEV_FLAG_READONLY;
  g_uefi.flags |= BLKDEV_FLAG_BOOT_ONLY;
  g_devtab[0] = &g_disk0;
  g_devtab[1] = &g_disk1;
  g_devtab[2] = &g_disk2;
  g_devtab[3] = &g_disk3;
  g_devtab[4] = &g_usb0;
  g_devtab[5] = &g_usb1;
  g_devtab[6] = &g_usb2;
  g_devtab[7] = &g_cdrom0;
  g_devtab[8] = &g_cdrom1;
  g_devtab[9] = &g_ramdisk;
  g_devtab[10] = &g_uefi;
  g_devtab_n = 11u;
  memset(&g_root, 0, sizeof(g_root));
  g_root.kind = VFS_KIND_NOVUSFS;
  g_root.root = 1u;
  g_root.lookup = root_lookup;
  g_root.read = root_read;
  g_root.stat = root_stat;

  /* 1. Mount, unmount, mount again: the slot has to come back. The old
   *    counters allowed two mounts of a type per boot, so the third pass
   *    failed even though nothing was mounted at that point. */
  for (int i = 0; i < 4; i++) {
    const vfs_mount_t *m;

    reset_all();
    CHECK(mountcfg_mount("/media/usb0", "usb0", "fat") == 0);
    m = mount_at("/media/usb0");
    CHECK(m != NULL);
    CHECK(m != NULL && m->readonly == 1u);
    CHECK(mountcfg_umount("/media/usb0") == 0);
    CHECK(mount_at("/media/usb0") == NULL);
    /* umount releases the volume instead of parking it for the rest of the
     * boot: the back end must have been unmounted exactly once per cycle. */
    CHECK(fat_unmounts == i + 1);
  }
  CHECK(fat_mounts == 4);

  /* 2. Two different volumes of one type can be mounted at the same time,
   *    and they get different back ends. */
  reset_all();
  CHECK(mountcfg_mount("/media/usb0", "usb0", "fat") == 0);
  CHECK(mountcfg_mount("/media/usb1", "usb1", "fat") == 0);
  CHECK(mount_at("/media/usb0") != NULL && mount_at("/media/usb1") != NULL);
  CHECK(mount_at("/media/usb0") != NULL && mount_at("/media/usb1") != NULL &&
        mount_at("/media/usb0")->fs->ctx != mount_at("/media/usb1")->fs->ctx);

  /* 3. A third volume of the same type mounts too. The back-end table used to
   *    hold two entries per file system kind, so the third FAT volume was
   *    refused with "no free fat slot" even though a mount point and a view
   *    slot were both free - and it stayed refused until one of the two
   *    earlier volumes was unmounted. */
  reset_all();
  CHECK(mountcfg_mount("/disk0", "disk0", "fat") == 0);
  CHECK(mount_at("/disk0") != NULL);
  CHECK(mount_at("/disk0") != NULL && mount_at("/media/usb0") != NULL &&
        mount_at("/media/usb1") != NULL);
  CHECK(mount_at("/disk0") != NULL && mount_at("/media/usb0") != NULL &&
        mount_at("/media/usb1") != NULL &&
        mount_at("/disk0")->fs->ctx != mount_at("/media/usb0")->fs->ctx &&
        mount_at("/media/usb0")->fs->ctx != mount_at("/media/usb1")->fs->ctx);

  /* 4. Each release hands only its own context back: the other two volumes
   *    stay mounted and keep their back ends. */
  CHECK(mountcfg_umount("/disk0") == 0);
  CHECK(mount_at("/disk0") == NULL);
  CHECK(mount_at("/media/usb0") != NULL && mount_at("/media/usb1") != NULL);
  CHECK(mountcfg_mount("/disk0", "disk0", "fat") == 0);
  CHECK(mount_at("/disk0") != NULL && mount_at("/disk0")->fs->ctx != NULL);
  CHECK(mountcfg_umount("/disk0") == 0);
  CHECK(mountcfg_umount("/media/usb0") == 0);
  CHECK(mountcfg_umount("/media/usb1") == 0);

  /* 5. Mounting onto a mount point that is already taken is refused before
   *    a back-end slot is touched, and the two volumes that are mounted stay
   *    reachable afterwards. */
  reset_all();
  CHECK(mountcfg_mount("/media/usb0", "usb0", "fat") == 0);
  CHECK(mountcfg_mount("/media/usb0", "usb1", "fat") == -1);
  CHECK(log_has("path is not a free mount point"));
  CHECK(mount_at("/media/usb0") != NULL && mount_at("/media/usb1") == NULL);
  CHECK(mountcfg_mount("/media/usb1", "usb1", "fat") == 0);
  CHECK(mountcfg_umount("/media/usb1") == 0);
  CHECK(mountcfg_umount("/media/usb0") == 0);

  /* 6. A volume that fails to mount does not burn a slot either, and the
   *    failure names the back end. */
  reset_all();
  fat_mount_result = -1;
  CHECK(mountcfg_mount("/media/usb0", "usb0", "fat") == -1);
  CHECK(log_has("fat cannot mount"));
  fat_mount_result = 0;
  CHECK(mountcfg_mount("/media/usb0", "usb0", "fat") == 0);
  CHECK(mountcfg_mount("/media/usb1", "usb1", "fat") == 0);
  CHECK(mountcfg_umount("/media/usb0") == 0);
  CHECK(mountcfg_umount("/media/usb1") == 0);

  /* 7. A writable back end is flushed before it is released: unmount drops
   *    the cached blocks, so anything staged has to reach the medium first. */
  reset_all();
  CHECK(mountcfg_mount("/disk0", "disk0", "novusfs") == 0);
  {
    int syncs_before = novus_syncs;
    int unmounts_before = novus_unmounts;
    busy_view = vfs_mount_find_path("/disk0")->fs;
    CHECK(mountcfg_mount("/disk1", "disk0", "novusfs") == SVC_EBUSY);
    CHECK(mountcfg_umount("/disk0") == SVC_EBUSY);
    CHECK(vfs_mount_find_path("/disk0")->fs == busy_view);
    CHECK(novus_syncs == syncs_before && novus_unmounts == unmounts_before);
    busy_view = NULL;
    sync_error = -1;
    CHECK(mountcfg_umount("/disk0") == SVC_EIO);
    CHECK(vfs_mount_find_path("/disk0") && novus_unmounts == unmounts_before);
    sync_error = 0;
    syncs_before++;
    CHECK(mountcfg_umount("/disk0") == 0);
    CHECK(novus_syncs == syncs_before + 1);
    CHECK(novus_unmounts == unmounts_before + 1);
  }
  /* ... and the NovusFS slot serves the next mount, not just the second. */
  CHECK(mountcfg_mount("/disk0", "disk0", "novusfs") == 0);
  CHECK(mountcfg_umount("/disk0") == 0);
  CHECK(mountcfg_mount("/disk1", "usb0", "novusfs") == 0);
  CHECK(mountcfg_umount("/disk1") == 0);

  /* 8. A NovusFS mount that fails is refused and gives its slot back. */
  reset_all();
  novus_mount_result = -1;
  CHECK(mountcfg_mount("/disk0", "disk0", "novusfs") == -1);
  CHECK(log_has("novusfs cannot mount"));
  novus_mount_result = 0;
  CHECK(mountcfg_mount("/disk0", "disk0", "novusfs") == 0);
  CHECK(mountcfg_mount("/disk1", "disk1", "novusfs") == -1); /* unknown device */
  CHECK(mountcfg_umount("/disk0") == 0);

  /* 9. The other back ends are released the same way. */
  reset_all();
  CHECK(mountcfg_mount("/media/cdrom0", "usb0", "iso9660") == 0);
  CHECK(mount_at("/media/cdrom0") != NULL && mount_at("/media/cdrom0")->readonly == 1u);
  CHECK(mountcfg_umount("/media/cdrom0") == 0);
  CHECK(iso_unmounts >= 1);
  CHECK(mountcfg_mount("/disk0", "disk0", "ext4") == 0);
  CHECK(mountcfg_umount("/disk0") == 0);
  CHECK(ext4_unmounts >= 1);
  CHECK(mountcfg_mount("/disk0", "disk0", "ntfs") == 0);
  CHECK(mountcfg_umount("/disk0") == 0);
  CHECK(ntfs_unmounts >= 1);
  CHECK(mountcfg_mount("/media/usb0", "usb0", "exfat") == 0);
  CHECK(mountcfg_umount("/media/usb0") == 0);
  CHECK(mountcfg_mount("/media/usb0", "usb0", "exfat") == 0);
  CHECK(mountcfg_umount("/media/usb0") == 0);
  CHECK(exfat_mounts == 2);

  /* 10. Umounting something that is not mounted still refuses. */
  CHECK(mountcfg_umount("/media/usb1") == -1);

  /* 11. Auto-detection has to recognise a *bootable* ISO 9660 image. El
   *     Torito puts the type 0 boot record at LBA 16 and the primary
   *     descriptor at LBA 17; probing only the first descriptor said "no
   *     recognised volume" for every install CD and for the live ISO. */
  reset_all();
  iso_img_reset();
  g_iso_img_on = 1;
  {
    int before = iso_mounts;

    CHECK(mountcfg_mount("/media/cdrom0", "usb0", NULL) == 0);
    CHECK(iso_mounts == before + 1);
    CHECK(mount_at("/media/cdrom0") != NULL);
    CHECK(mountcfg_umount("/media/cdrom0") == 0);
  }
  /* ... and a medium with no descriptor at all is still refused. */
  g_iso_img_on = 0;
  reset_all();
  CHECK(mountcfg_mount("/media/cdrom0", "usb0", NULL) == -1);
  CHECK(log_has("no recognised volume"));

  /* 12. More than two devices of one class: every detected device gets a
   *     logical name. The table used to stop at two per class, so a third
   *     disk was never named - and an unnamed device cannot be written in
   *     mounts.json or typed at the shell's `mount` prompt at all, because
   *     its physical name is ahciN, not diskN. It stayed unreachable for the
   *     whole boot. */
  reset_all();
  {
    static const char *want[9] = {
      "disk0", "disk1", "disk2", "disk3", "usb0", "usb1", "usb2",
      "cdrom0", "cdrom1"
    };
    UINT32 i;
    int    named = 1;
    int    before;

    g_devtab_on = 1;
    CHECK(mountcfg_apply() == 0);
    for (i = 0; i < 9u; i++) {
      const char *got = mountcfg_logical_name(i);

      if (got == NULL || strcmp(got, want[i]) != 0) {
        fprintf(stderr, "devmap %u: got %s want %s\n", i,
                got != NULL ? got : "(null)", want[i]);
        named = 0;
      }
    }
    CHECK(named);
    /* The in-memory ramdisk and the firmware-owned boot disk are not volumes
     * a user can mount, so they get no name. */
    CHECK(mountcfg_logical_name(9) == NULL);
    CHECK(mountcfg_logical_name(10) == NULL);
    CHECK(mountcfg_logical_name(11) == NULL); /* past the end, not a crash */
    /* ... and the third disk really is reachable under that name: mounting
     * it at a free allowed mount point reaches the *third* device, not the
     * first one the fallback name lookup would have found. */
    before = fat_mounts;
    CHECK(mountcfg_mount("/disk1", "disk2", "fat") == 0);
    CHECK(fat_mounts == before + 1);
    CHECK(mount_at("/disk1") != NULL);
    CHECK(mount_at("/disk1") != NULL &&
          ((fat_fs_t *)mount_at("/disk1")->fs->ctx)->dev == &g_disk2);
    CHECK(mountcfg_umount("/disk1") == 0);
    g_devtab_on = 0;
  }

  /* 13. Seven FAT volumes at once - four hard disks and three sticks. This is
   *     what the root layout now publishes (/disk0..3, /media/usb0..3), and
   *     the old two-per-kind back-end table made five of them impossible. */
  reset_all();
  {
    static const struct {
      const char *path;
      const char *dev;
    } vols[7] = {
      {"/disk0", "disk0"}, {"/disk1", "disk1"}, {"/disk2", "disk2"},
      {"/disk3", "disk3"}, {"/media/usb0", "usb0"},
      {"/media/usb1", "usb1"}, {"/media/usb2", "usb2"}
    };
    const void *seen[7];
    UINT32      i;
    UINT32      j;
    int         distinct = 1;
    int         all_mounted = 1;

    for (i = 0; i < 7u; i++) {
      if (mountcfg_mount(vols[i].path, vols[i].dev, "fat") != 0) {
        all_mounted = 0;
      }
      seen[i] = mount_at(vols[i].path) != NULL ? mount_at(vols[i].path)->fs->ctx
                                               : NULL;
      if (seen[i] == NULL) {
        all_mounted = 0;
      }
    }
    CHECK(all_mounted);
    for (i = 0; i < 7u; i++) {
      for (j = i + 1u; j < 7u; j++) {
        if (seen[i] != NULL && seen[i] == seen[j]) {
          distinct = 0;
        }
      }
    }
    CHECK(distinct);
    for (i = 0; i < 7u; i++) {
      CHECK(mountcfg_umount(vols[i].path) == 0);
    }
    CHECK(mount_at("/media/usb2") == NULL);
  }

  printf("[MOUNTCFG-TEST] %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
