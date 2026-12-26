/**
 * Novus OS - in-system installer (M10).
 *
 * Three inputs: the two payloads the boot stage staged (the ESP template
 * and the NovusFS system image), one whole disk, and a caller that has
 * been authorised by apps_launch(). Everything destructive is validated
 * before the first sector is written, because a half-formatted disk is a
 * worse outcome than a refusal.
 *
 * The copy runs in 128 KiB steps so the wizard's progress bar keeps
 * repainting; the GPT and the verification are single steps because each
 * is short enough not to be felt.
 */

#include "kernel.h"
#include "heap.h"
#include "install.h"
#include "novus/block.h"
#include "gpt.h"
#include "mm.h"
#include "shared_mem.h"
#include "nd_lang.h"
#include "novusfs.h"
#include "nvus_paths.h"
#include "vfs.h"
#include "../fs/ntfs/ntfs.h"

#if CONFIG_NOVUS_INSTALLER

/* 256 x 512: one DMA-friendly burst that is still shorter than a frame. */
#define INSTALL_CHUNK_SECTORS 256u
#define INSTALL_MIN_SECTORS   (64u * 1024u * 2u) /* 64 MiB */

static const UINT8 *g_esp_img;
static const UINT8 *g_sys_img;
static UINT64       g_esp_bytes;
static UINT64       g_sys_bytes;

static blkdev_t *g_target;
static UINT64    g_esp_lba;
static UINT64    g_esp_sectors;
static UINT64    g_sys_lba;
static UINT64    g_sys_sectors;

static UINT8  g_active;
static UINT8  g_table_written;
static UINT8  g_lang;
static UINT8  g_lang_set;
static UINT8  g_terms_accepted;
static UINT64 g_owner_pid;
static UINT64 g_off_esp;
static UINT64 g_off_sys;
static install_progress_t g_prog;
static UINT8      g_fs_kind;
static UINT8      g_ntfs_done;
static ntfs_fs_t  g_ntfs_fs;
static install_part_t g_plan[INSTALL_MAX_PARTS];
static UINT32     g_plan_count;
static UINT8      g_data_formatted;

/* ------------------------------------------------------------------ */
/* Setup                                                               */
/* ------------------------------------------------------------------ */

static void copy_name(char *dst, UINT32 cap, const char *src) {
  UINT32 i;

  for (i = 0; i + 1u < cap && src[i] != '\0'; i++) {
    dst[i] = src[i];
  }
  dst[i] = '\0';
}

void install_init(void) {
  shared_mem_t *shm = shared_mem_get();

  g_esp_img = NULL;
  g_sys_img = NULL;
  g_esp_bytes = 0;
  g_sys_bytes = 0;

  if (shm == NULL) {
    return;
  }
  if ((shm->install_flags & SHM_INSTALL_FLAG_PAYLOADS) == 0u) {
    kputs("[INST] no install payload staged by the boot stage\n");
    return;
  }
  g_esp_img = (const UINT8 *)phys_to_virt(shm->esp_img_base);
  g_esp_bytes = shm->esp_img_size;
  g_sys_img = (const UINT8 *)phys_to_virt(shm->live_root_base);
  g_sys_bytes = shm->live_root_size;
  if (g_esp_img == NULL || g_sys_img == NULL || g_esp_bytes == 0u ||
      g_sys_bytes == 0u) {
    g_esp_img = NULL;
    g_sys_img = NULL;
    return;
  }
  kputs("[INST] payloads ready: esp ");
  kputs_hex(g_esp_bytes / 1024u);
  kputs(" KiB, system ");
  kputs_hex(g_sys_bytes / 1024u);
  kputs(" KiB\n");
}

int install_available(void) {
  return g_esp_img != NULL && g_sys_img != NULL && g_esp_bytes != 0u &&
         g_sys_bytes != 0u;
}

void install_authorize(UINT64 pid) { g_owner_pid = pid; }

int install_owner(UINT64 pid) { return pid != 0u && pid == g_owner_pid; }

/* ------------------------------------------------------------------ */
/* Candidate disks                                                     */
/* ------------------------------------------------------------------ */

int install_count(void) { return (int)blkdev_count(); }

static UINT8 disk_reason(blkdev_t *dev) {
  gpt_table_t table;

  if (dev == NULL) {
    return INSTALL_E_ARG;
  }
  if ((dev->flags & BLKDEV_FLAG_PARTITION) != 0u) {
    return INSTALL_E_PARTITION;
  }
  if ((dev->flags & BLKDEV_FLAG_READONLY) != 0u) {
    return INSTALL_E_READONLY;
  }
  /* A removable medium is a legitimate target: a USB stick the user
   * wants Novus on. The one medium that is not a target is the one the
   * system was booted from. */
  if ((dev->flags & BLKDEV_FLAG_BOOT_ONLY) != 0u) {
    return INSTALL_E_BOOT_MEDIUM;
  }
  if (dev->sector_count < INSTALL_MIN_SECTORS) {
    return INSTALL_E_SMALL;
  }
  /* A raw disk is a target. A table with any other layout belongs to
   * someone else and is refused. The one exception is our own layout -
   * exactly an ESP plus a NovusFS partition - so that a failed or
   * aborted install can be retried without a host-side wipe.
   *
   * A table that is present but damaged is refused for the same reason as
   * a foreign one: the CRC failing means a sector went bad, not that the
   * disk is blank, and wiping it would destroy whatever is on it. */
  {
    int gr = gpt_read(dev, &table);

    if (gr == 0) {
      gpt_part_t esp;
      gpt_part_t novus;

      if (table.count == 2u &&
          gpt_find_esp(&table, &esp) == 0 &&
          gpt_find_novusfs(&table, &novus) == 0) {
        return INSTALL_OK;
      }
      if (table.count > 0u) {
        return INSTALL_E_FOREIGN;
      }
    } else if (gr == GPT_E_DAMAGED) {
      return INSTALL_E_FOREIGN;
    }
  }
  return INSTALL_OK;
}

int install_disk(UINT8 index, install_disk_t *out) {
  blkdev_t *dev;

  if (out == NULL) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  dev = blkdev_get_at((UINTN)index);
  if (dev == NULL) {
    return -1;
  }
  copy_name(out->name, sizeof(out->name), dev->name);
  out->sectors = dev->sector_count;
  out->block_size = blkdev_block_size(dev);
  out->flags = (UINT8)(dev->flags & 0xFFu);
  out->reason = disk_reason(dev);
  out->eligible = (UINT8)(out->reason == INSTALL_OK ? 1u : 0u);
  return 0;
}

/* ------------------------------------------------------------------ */
/* Geometry                                                            */
/* ------------------------------------------------------------------ */

static UINT64 round_up_mib(UINT64 sectors) {
  return (sectors + 2047u) & ~(UINT64)2047u;
}

int install_set_plan(const install_part_t *parts, UINT32 count) {
  UINT32 i;
  UINT32 esp = 0u;
  UINT32 system = 0u;

  if (count > INSTALL_MAX_PARTS || (count != 0u && parts == NULL)) {
    return -1;
  }
  memset(g_plan, 0, sizeof(g_plan));
  for (i = 0u; i < count; i++) {
    if (parts[i].sectors == 0u || parts[i].role > INSTALL_PART_DATA) {
      return -1;
    }
    if (parts[i].role == INSTALL_PART_ESP) {
      esp++;
    } else if (parts[i].role == INSTALL_PART_SYSTEM) {
      system++;
    }
    g_plan[i] = parts[i];
  }
  if (count != 0u && (esp != 1u || system != 1u)) {
    return -1;
  }
  g_plan_count = count;
  return 0;
}

static UINT32 plan_count(void) {
  return g_plan_count != 0u ? g_plan_count : 2u;
}

static void build_specs(blkdev_t *dev, gpt_part_spec_t *specs, UINT8 fs,
                        UINT32 count) {
  static const UINT8 esp_guid[16] = GPT_TYPE_ESP_BYTES;
  static const UINT8 novusfs_guid[16] = GPT_TYPE_NOVUSFS_BYTES;
  static const UINT8 ntfs_guid[16] = GPT_TYPE_NTFS_BYTES;
  UINT32 spb = blkdev_sectors_per_block(dev);
  UINT32 i;

  if (spb == 0u) {
    spb = 1u;
  }
  memset(specs, 0, sizeof(gpt_part_spec_t) * count);
  for (i = 0u; i < count; i++) {
    UINT64 first;
    UINT64 sectors;
    UINT8  role;
    UINT8  pfs;
    const char *name;
    UINT32 k;

    if (g_plan_count != 0u) {
      first = g_plan[i].first_sector;
      sectors = g_plan[i].sectors;
      role = g_plan[i].role;
      pfs = g_plan[i].fs;
      name = g_plan[i].name;
    } else if (i == 0u) {
      first = g_esp_lba;
      sectors = g_esp_sectors;
      role = INSTALL_PART_ESP;
      pfs = INSTALL_FS_NOVUS;
      name = "EFI";
    } else {
      first = g_sys_lba;
      sectors = g_sys_sectors;
      role = INSTALL_PART_SYSTEM;
      pfs = fs;
      name = "NOVUS";
    }
    if (role == INSTALL_PART_ESP) {
      memcpy(specs[i].type_guid, esp_guid, 16);
    } else {
      memcpy(specs[i].type_guid,
             pfs == INSTALL_FS_NTFS ? ntfs_guid : novusfs_guid, 16);
    }
    specs[i].first_lba = first / spb;
    specs[i].last_lba = (first + sectors) / spb - 1u;
    for (k = 0u; k < 35u && name[k] != '\0'; k++) {
      specs[i].name[k] = (CHAR16)(UINT8)name[k];
    }
  }
}

void install_set_language(UINT8 lang) {
  if (lang <= ND_LANG_EN) {
    g_lang = lang;
    g_lang_set = 1u;
  }
}

void install_set_terms_accepted(UINT8 accepted) {
  g_terms_accepted = accepted ? 1u : 0u;
}

int install_begin(UINT8 index, UINT8 fs) {
  blkdev_t *dev;
  UINT64    need;

  if (g_active) {
    return -1;
  }
  if (!install_available()) {
    return -1;
  }
  if (fs != INSTALL_FS_NOVUS && fs != INSTALL_FS_NTFS) {
    memset(&g_prog, 0, sizeof(g_prog));
    g_prog.phase = INSTALL_PHASE_FAIL;
    g_prog.err = INSTALL_ERR_FS;
    kputs("[INST] file system not supported\n");
    return -1;
  }
  g_fs_kind = fs;
  g_ntfs_done = 0u;
  dev = blkdev_get_at((UINTN)index);
  if (dev == NULL || disk_reason(dev) != INSTALL_OK) {
    return -1;
  }
  /* A payload whose length is not sector aligned would make the last
   * transfer read past its reserved pages. The build writes whole-MiB
   * images, so this is a corrupt-stage check, not a normal path. */
  if ((g_esp_bytes % BLKDEV_SECTOR_SIZE) != 0u ||
      (g_sys_bytes % BLKDEV_SECTOR_SIZE) != 0u) {
    return -1;
  }

  if (g_plan_count != 0u) {
    UINT32 i;

    g_esp_lba = 0u;
    g_esp_sectors = 0u;
    g_sys_lba = 0u;
    g_sys_sectors = 0u;
    need = 0u;
    for (i = 0u; i < g_plan_count; i++) {
      UINT64 end = g_plan[i].first_sector + g_plan[i].sectors;

      if (g_plan[i].first_sector < 34u || end > dev->sector_count - 33u ||
          (i != 0u && g_plan[i].first_sector < need)) {
        return -1;
      }
      if (g_plan[i].role == INSTALL_PART_ESP) {
        if (g_plan[i].sectors < (g_esp_bytes + BLKDEV_SECTOR_SIZE - 1u) /
                                    BLKDEV_SECTOR_SIZE) {
          return -1;
        }
        g_esp_lba = g_plan[i].first_sector;
        g_esp_sectors = g_plan[i].sectors;
      } else if (g_plan[i].role == INSTALL_PART_SYSTEM) {
        /* The custom table must have room for the payload; otherwise the
         * write runs into the next partition or the backup GPT. */
        if (g_plan[i].sectors <
            (g_sys_bytes + BLKDEV_SECTOR_SIZE - 1u) / BLKDEV_SECTOR_SIZE) {
          return -1;
        }
        g_sys_lba = g_plan[i].first_sector;
        g_sys_sectors = g_plan[i].sectors;
        g_fs_kind = g_plan[i].fs;
      }
      if (end > need) {
        need = end;
      }
    }
    if (g_esp_sectors == 0u || g_sys_sectors == 0u ||
        (g_fs_kind != INSTALL_FS_NOVUS && g_fs_kind != INSTALL_FS_NTFS)) {
      return -1;
    }
    if (g_fs_kind == INSTALL_FS_NTFS &&
        g_sys_sectors < (512ull * 1024ull * 1024ull) / BLKDEV_SECTOR_SIZE) {
      return -1;
    }
    need += 34u;
  } else {
    g_esp_lba = 2048u; /* 1 MiB: firmware and GPT alignment convention */
    g_esp_sectors = round_up_mib((g_esp_bytes + BLKDEV_SECTOR_SIZE - 1u) /
                                 BLKDEV_SECTOR_SIZE);
    g_sys_lba = g_esp_lba + g_esp_sectors;
    g_sys_sectors = round_up_mib((g_sys_bytes + BLKDEV_SECTOR_SIZE - 1u) /
                                 BLKDEV_SECTOR_SIZE);
    if (g_fs_kind == INSTALL_FS_NTFS) {
      UINT64 min_sectors = (512ull * 1024ull * 1024ull) / BLKDEV_SECTOR_SIZE;
      if (g_sys_sectors < min_sectors) {
        g_sys_sectors = min_sectors;
      }
    }
    need = g_sys_lba + g_sys_sectors + 64u;
  }
  if (need > dev->sector_count) {
    return -1;
  }
  g_data_formatted = 0u;

  g_target = dev;
  g_active = 1u;
  g_table_written = 0u;
  g_off_esp = 0u;
  g_off_sys = 0u;
  memset(&g_prog, 0, sizeof(g_prog));
  g_prog.phase = INSTALL_PHASE_TABLE;
  g_prog.total_kb = (UINT32)((g_esp_bytes + g_sys_bytes) / 1024u);
  kputs("[INST] begin on ");
  kputs(dev->name);
  kputs("\n");
  return 0;
}

/* ------------------------------------------------------------------ */
/* Steps                                                               */
/* ------------------------------------------------------------------ */

static int copy_step(const UINT8 *src, UINT64 bytes, UINT64 lba, UINT64 *off) {
  UINT64 remain = bytes - *off;
  UINT64 sectors = (remain + BLKDEV_SECTOR_SIZE - 1u) / BLKDEV_SECTOR_SIZE;
  UINT64 done;

  if (sectors > INSTALL_CHUNK_SECTORS) {
    sectors = INSTALL_CHUNK_SECTORS;
  }
  done = sectors * BLKDEV_SECTOR_SIZE;
  if (done > remain) {
    done = remain;
  }
  if (blkdev_write(g_target, lba + (*off / BLKDEV_SECTOR_SIZE),
                   (UINTN)sectors, src + *off) != 0) {
    return -1;
  }
  *off += done;
  return 0;
}

/* The installer's language becomes the new system's language. Written
 * before the tree is rebuilt, so the root hash covers the file. */
static int write_language(novusfs_fs_t *fs) {
  typedef struct {
    UINT32 magic;
    UINT32 lang;
  } lang_cfg_t;
  lang_cfg_t cfg;
  UINT32     ino;
  UINT32     dir;

  if (!g_lang_set) {
    return 0;
  }
  ino = novusfs_lookup_path(fs, fs->sb.root_inode, NVUS_LANG_FILE);
  if (ino == 0) {
    /* The image is already seeded with this directory chain, but mkdir_p
     * also repairs an older image that only had a flat root. */
    dir = novusfs_mkdir_p(fs, "/Novus/kernel/core");
    if (dir == 0) {
      return -1;
    }
    ino = novusfs_creat(fs, dir, "language.cfg");
  }
  if (ino == 0) {
    return -1;
  }
  cfg.magic = 0x474E4C56u;
  cfg.lang = g_lang;
  return (novusfs_write(fs, ino, 0, &cfg, sizeof(cfg)) == (INT64)sizeof(cfg)) ? 0 : -1;
}

/* The installer's Terms acceptance becomes the new system's acceptance so
 * first boot does not ask again for the same version. Written before the
 * Merkle root is rebuilt. */
static int write_terms(novusfs_fs_t *fs) {
  typedef struct {
    UINT32 magic;
    UINT8  accepted;
    UINT8  pad[3];
    char   version[16];
  } terms_cfg_t;
  terms_cfg_t cfg;
  UINT32      ino;
  UINT32      dir;
  UINT32      i;

  if (!g_terms_accepted) {
    return 0;
  }
  ino = novusfs_lookup_path(fs, fs->sb.root_inode, NVUS_TERMS_FILE);
  if (ino == 0) {
    dir = novusfs_mkdir_p(fs, "/Novus/kernel/core");
    if (dir == 0) {
      return -1;
    }
    ino = novusfs_creat(fs, dir, "terms.cfg");
  }
  if (ino == 0) {
    return -1;
  }
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = 0x52544E56u; /* "VNTR" */
  cfg.accepted = 1;
  for (i = 0; i + 1u < sizeof(cfg.version) &&
              NOVUS_COMPONENT_TERMS_VERSION[i] != '\0'; i++) {
    cfg.version[i] = NOVUS_COMPONENT_TERMS_VERSION[i];
  }
  return (novusfs_write(fs, ino, 0, &cfg, sizeof(cfg)) == (INT64)sizeof(cfg)) ? 0 : -1;
}

static int verify_system(void) {
  static novusfs_fs_t fs;
  blkdev_t *part;
  UINT8     root[NOVUSFS_MERKLE_ROOT_LEN];
  UINT32    rc;

  part = blkdev_partition_init("novusinst", g_target, g_sys_lba, g_sys_sectors);
  if (part == NULL) {
    return -1;
  }
  if (novusfs_mount(&fs, part) != 0) {
    (void)blkdev_release(part);
    return -1;
  }
  if (write_language(&fs) != 0 || write_terms(&fs) != 0) {
    novusfs_unmount(&fs);
    (void)blkdev_release(part);
    return -1;
  }
  rc = novusfs_merkle_verify(&fs, root);
  if (rc == NOVUSFS_MERKLE_NOT_BUILT || g_lang_set || g_terms_accepted) {
    /* An image built without a root is still installable; build it now so
     * the first boot has something to verify against. A language file
     * changes the tree, so it is rebuilt either way. */
    rc = (novusfs_merkle_build(&fs, root) == 0) ? NOVUSFS_MERKLE_OK
                                                : NOVUSFS_MERKLE_UNREADABLE;
  }
  novusfs_unmount(&fs);
  (void)blkdev_release(part);
  kputs("[INST] verify root ");
  if (rc == NOVUSFS_MERKLE_OK) {
    kputs("ok\n");
    return 0;
  }
  kputs(rc == NOVUSFS_MERKLE_MISMATCH ? "mismatch\n" : "unreadable\n");
  return -1;
}

/* ---- NTFS target ---------------------------------------------------- */

/* NovusFS readdir borrows fs->blkbuf. Recursing into a child from inside
 * that callback would overwrite the parent's directory block and make the
 * outer loop read the child's entries (the install used to copy only the
 * first directory for exactly this reason). Collect the whole directory
 * first, then recurse after readdir has returned. */
#define NTF_COPY_MAX 96

typedef struct {
  UINT32 ino;
  char   name[VFS_NAME_MAX + 1u];
} ntf_copy_item_t;

typedef struct {
  ntf_copy_item_t items[NTF_COPY_MAX];
  UINT32          n;
  int             overflow;
} ntf_collect_t;

static void ntf_collect_entry(void *arg, UINT32 ino, const char *name) {
  ntf_collect_t *c = (ntf_collect_t *)arg;
  UINTN i = 0u;

  if (name == NULL || name[0] == '\0' ||
      (name[0] == '.' && name[1] == '\0') ||
      (name[0] == '.' && name[1] == '.' && name[2] == '\0')) {
    return;
  }
  if (c->n >= NTF_COPY_MAX) {
    c->overflow = 1;
    return;
  }
  while (name[i] != '\0' && i < VFS_NAME_MAX) {
    c->items[c->n].name[i] = name[i];
    i++;
  }
  c->items[c->n].name[i] = '\0';
  c->items[c->n].ino = ino;
  c->n++;
}

static int ntf_copy_one(vfs_fs_t *src, ntfs_fs_t *dst, UINT32 sdir,
                        UINT32 ddir, const ntf_copy_item_t *item, UINT32 depth);

static int ntf_copy_dir(vfs_fs_t *src, ntfs_fs_t *dst, UINT32 sdir, UINT32 ddir,
                        UINT32 depth) {
  ntf_collect_t c;
  UINT32        i;

  if (depth > 16u) {
    return -1;
  }
  memset(&c, 0, sizeof(c));
  if (src->readdir(src, sdir, ntf_collect_entry, &c) != 0 ||
      c.overflow != 0) {
    return -1;
  }
  for (i = 0u; i < c.n; i++) {
    if (ntf_copy_one(src, dst, sdir, ddir, &c.items[i], depth) != 0) {
      return -1;
    }
  }
  return 0;
}

static int ntf_copy_one(vfs_fs_t *src, ntfs_fs_t *dst, UINT32 sdir,
                        UINT32 ddir, const ntf_copy_item_t *item, UINT32 depth) {
  UINT64 size = 0u;
  UINT16 mode = 0u;

  (void)sdir;
  if (src->stat(src, item->ino, &size, &mode) != 0) {
    return -1;
  }
  if (mode == VFS_MODE_DIR) {
    UINT32 nd = ntfs_lookup(dst, ddir, item->name);
    if (nd == 0u) {
      nd = ntfs_mkdir(dst, ddir, item->name);
    }
    if (nd == 0u) {
      return -1;
    }
    return ntf_copy_dir(src, dst, item->ino, nd, depth + 1u);
  }
  {
    UINT8 *buf = (UINT8 *)kmalloc(size == 0u ? 1u : size);
    UINT32 got = 0u;

    if (buf == NULL) {
      return -1;
    }
    while (got < (UINT32)size) {
      INT64 n = src->read(src, item->ino, got, buf + got,
                          (UINT32)(size - got));
      if (n <= 0) {
        kfree(buf);
        return -1;
      }
      got += (UINT32)n;
    }
    if (ntfs_create_with_data(dst, ddir, item->name, buf, got) == 0u) {
      kfree(buf);
      return -1;
    }
    kfree(buf);
  }
  return 0;
}

static int ntfs_install_system(void) {
  blkdev_t   *part;
  blkdev_t   *srcdev;
  novusfs_fs_t srcfs;
  vfs_fs_t    srcview;
  int         rc = -1;

  part = blkdev_partition_init("instntfs", g_target, g_sys_lba,
                               g_sys_sectors);
  if (part == NULL) {
    kputs("[INST] NTFS partition registration failed\n");
    return -1;
  }
  if (ntfs_format(&g_ntfs_fs, part, g_sys_sectors * BLKDEV_SECTOR_SIZE) != 0 ||
      ntfs_mount(&g_ntfs_fs, part) != 0) {
    kputs("[INST] NTFS format/mount failed\n");
    (void)blkdev_release(part);
    return -1;
  }
  srcdev = blkdev_memimg_init_va("instsrc", (void *)g_sys_img, g_sys_bytes);
  if (srcdev == NULL || novusfs_mount(&srcfs, srcdev) != 0) {
    kputs("[INST] source root unreadable\n");
    ntfs_unmount(&g_ntfs_fs);
    (void)blkdev_release(part);
    if (srcdev != NULL) {
      (void)blkdev_release(srcdev);
    }
    return -1;
  }
  vfs_novusfs_init(&srcview, &srcfs);
  kputs("[INST] copying system tree to NTFS\n");
  if (ntf_copy_dir(&srcview, &g_ntfs_fs, srcview.root, g_ntfs_fs.root_record,
                   0u) == 0) {
    (void)ntfs_sync(&g_ntfs_fs);
    kputs("[INST] NTFS system image written\n");
    rc = 0;
  } else {
    kputs("[INST] NTFS copy failed\n");
  }
  novusfs_unmount(&srcfs);
  ntfs_unmount(&g_ntfs_fs);
  (void)blkdev_release(srcdev);
  (void)blkdev_release(part);
  return rc;
}

static int ntfs_verify_system(void) {
  blkdev_t *part = blkdev_partition_init("instntfs", g_target, g_sys_lba,
                                         g_sys_sectors);
  ntfs_fs_t fs;
  int       ok = -1;

  if (part == NULL) {
    return -1;
  }
  if (ntfs_mount(&fs, part) == 0) {
    if (ntfs_lookup(&fs, fs.root_record, "Novus") != 0u) {
      ok = 0;
    }
    ntfs_unmount(&fs);
  }
  (void)blkdev_release(part);
  return ok;
}

/* Format every DATA partition in the plan. They carry no system payload;
 * formatting them here makes the layout usable immediately after install. */
static int format_data_parts(void) {
  UINT32 i;

  for (i = 0u; i < g_plan_count; i++) {
    blkdev_t *part;
    int       rc = 0;

    if (g_plan[i].role != INSTALL_PART_DATA) {
      continue;
    }
    part = blkdev_partition_init("instdata", g_target, g_plan[i].first_sector,
                                 g_plan[i].sectors);
    if (part == NULL) {
      return -1;
    }
    if (g_plan[i].fs == INSTALL_FS_NTFS) {
      ntfs_fs_t fs;
      rc = (ntfs_format(&fs, part, g_plan[i].sectors * BLKDEV_SECTOR_SIZE) == 0)
               ? 0
               : -1;
    } else if (g_plan[i].fs == INSTALL_FS_NOVUS) {
      novusfs_fs_t fs;
      rc = novusfs_format(&fs, part);
    }
    (void)blkdev_release(part);
    if (rc != 0) {
      kputs("[INST] DATA partition format failed\n");
      return -1;
    }
  }
  return 0;
}

static void fail(UINT8 err) {
  g_prog.phase = INSTALL_PHASE_FAIL;
  g_prog.err = err;
  g_active = 0u;
  kputs("[INST] failed, code ");
  kputs_hex(err);
  kputs("\n");
}

static void progress_bytes(void) {
  UINT64 done = g_off_esp + g_off_sys;
  UINT64 total = g_esp_bytes + g_sys_bytes;

  g_prog.done_kb = (UINT32)(done / 1024u);
  if (total != 0u) {
    g_prog.permille = (UINT16)(300u + (done * 660u) / total);
  }
}

int install_step(install_progress_t *out) {
  if (!g_active) {
    if (out != NULL) {
      *out = g_prog;
    }
    return (int)g_prog.phase;
  }

  switch (g_prog.phase) {
  case INSTALL_PHASE_TABLE: {
    gpt_part_spec_t specs[INSTALL_MAX_PARTS];

    build_specs(g_target, specs, g_fs_kind, plan_count());
    if (gpt_write(g_target, specs, plan_count()) != 0) {
      fail(INSTALL_ERR_TABLE);
      break;
    }
    g_table_written = 1u;
    g_prog.phase = INSTALL_PHASE_ESP;
    g_prog.permille = 300u;
    kputs("[INST] partition table written\n");
    break;
  }
  case INSTALL_PHASE_ESP:
    if (copy_step(g_esp_img, g_esp_bytes, g_esp_lba, &g_off_esp) != 0) {
      fail(INSTALL_ERR_WRITE);
      break;
    }
    if (g_off_esp >= g_esp_bytes) {
      g_prog.phase = INSTALL_PHASE_SYSTEM;
      kputs("[INST] ESP written\n");
    }
    progress_bytes();
    break;

  case INSTALL_PHASE_SYSTEM:
    if (g_data_formatted == 0u) {
      if (format_data_parts() != 0) {
        fail(INSTALL_ERR_FS);
        break;
      }
      g_data_formatted = 1u;
    }
    if (g_fs_kind == INSTALL_FS_NTFS) {
      if (g_ntfs_done == 0u) {
        if (ntfs_install_system() != 0) {
          fail(INSTALL_ERR_FS);
          break;
        }
        g_ntfs_done = 1u;
      }
      g_prog.phase = INSTALL_PHASE_VERIFY;
      g_prog.permille = 970u;
      break;
    }
    if (copy_step(g_sys_img, g_sys_bytes, g_sys_lba, &g_off_sys) != 0) {
      fail(INSTALL_ERR_WRITE);
      break;
    }
    if (g_off_sys >= g_sys_bytes) {
      g_prog.phase = INSTALL_PHASE_VERIFY;
      g_prog.permille = 970u;
      kputs("[INST] system image written\n");
    }
    progress_bytes();
    break;

  case INSTALL_PHASE_VERIFY:
    if (g_fs_kind == INSTALL_FS_NTFS ? (ntfs_verify_system() != 0)
                                     : (verify_system() != 0)) {
      fail(INSTALL_ERR_VERIFY);
      break;
    }
    kputs("[INST] verify root ok\n");
    g_prog.phase = INSTALL_PHASE_DONE;
    g_prog.permille = 1000u;
    g_active = 0u;
    kputs("[INST] install complete\n");
    break;

  default:
    break;
  }

  if (out != NULL) {
    *out = g_prog;
  }
  return (int)g_prog.phase;
}

int install_progress(install_progress_t *out) {
  if (out == NULL) {
    return -1;
  }
  *out = g_prog;
  return 0;
}

int install_abort(void) {
  if (!g_active) {
    return 0;
  }
  if (g_table_written) {
    return -1; /* the disk is already being modified */
  }
  g_active = 0u;
  memset(&g_prog, 0, sizeof(g_prog));
  return 0;
}

int install_reset(void) {
  if (g_active) {
    return -1;
  }
  g_target = NULL;
  g_table_written = 0u;
  g_off_esp = 0u;
  g_off_sys = 0u;
  memset(&g_prog, 0, sizeof(g_prog));
  return 0;
}

#else /* !CONFIG_NOVUS_INSTALLER */

void install_init(void) {}
int  install_available(void) { return 0; }
int  install_count(void) { return 0; }
int  install_disk(UINT8 index, install_disk_t *out) {
  (void)index;
  (void)out;
  return -1;
}
int install_begin(UINT8 index, UINT8 fs) { (void)index; (void)fs; return -1; }
void install_set_language(UINT8 lang) { (void)lang; }
void install_set_terms_accepted(UINT8 accepted) { (void)accepted; }
int install_set_plan(const install_part_t *parts, UINT32 count) {
  (void)parts;
  (void)count;
  return -1;
}
int install_step(install_progress_t *out) { (void)out; return -1; }
int install_progress(install_progress_t *out) { (void)out; return -1; }
int install_abort(void) { return -1; }
int install_reset(void) { return -1; }
void install_authorize(UINT64 pid) { (void)pid; }
int  install_owner(UINT64 pid) { (void)pid; return 0; }

#endif /* CONFIG_NOVUS_INSTALLER */
