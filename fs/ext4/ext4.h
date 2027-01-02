/**
 * Novus OS - ext4 driver (M12).
 *
 * The second file system Novus speaks. ext4 is what every Linux machine
 * has on disk, so a Novus install has to be able to read it, write it and
 * - for the installer - create it.
 *
 * This header describes the parts of the on-disk format the driver needs
 * and the API the rest of the kernel uses. The format itself is not
 * restated here: the comments name the offsets that matter, and the code
 * reads the structures byte by byte rather than through packed structs,
 * because a wrong alignment would be a silent data corruption.
 *
 * Scope of this milestone (read path, format, mount):
 *
 *   - superblock, including the 64-bit and metadata_csum variants
 *   - group descriptors, block and inode bitmaps
 *   - inodes and the extent tree (any depth)
 *   - directories, linear and htree indexed
 *   - mkfs: enough of a file system that Linux can mount it
 *
 * Journal replay, sparse files, xattr and the metadata checksums are the
 * next milestone; see docs/ext4 与 NTFS 驱动.md.
 */

#ifndef NOVUS_EXT4_H
#define NOVUS_EXT4_H

#include "kernel.h"
#include "novus/block.h"

/* ---- on-disk constants ------------------------------------------------ */

/* The superblock starts 1024 bytes into the volume, so it lives in
 * sector 2 of the block device. */
#define EXT4_SUPER_OFFSET 1024u
#define EXT4_SUPER_SIZE   1024u
#define EXT4_SUPER_MAGIC  0xEF53u

#define EXT4_ROOT_INO      2u
#define EXT4_BAD_BLOCKS_INO 1u
#define EXT4_LOST_FOUND_INO 11u

/* The inode number the first user file gets: 1..10 are reserved. */
#define EXT4_FIRST_INO 11u

#define EXT4_INODE_SIZE 256u
#define EXT4_MAX_GROUPS 64u
#define EXT4_NAME_MAX   255u

/* Block sizes this driver accepts: 1 KiB, 2 KiB and 4 KiB. A bigger block
 * would need a bigger bounce buffer than the driver has. */
#define EXT4_BLOCK_MIN 1024u
#define EXT4_BLOCK_MAX 4096u

/* Feature flags, as the superblock reports them. */
#define EXT4_COMPAT_HAS_JOURNAL        0x00000004u
#define EXT4_INCOMPAT_FILETYPE          0x00000002u
#define EXT4_INCOMPAT_RECOVER           0x00000004u
#define EXT4_INCOMPAT_META_BG           0x00000010u
#define EXT4_INCOMPAT_EXTENTS           0x00000040u
#define EXT4_INCOMPAT_64BIT             0x00000080u
#define EXT4_INCOMPAT_FLEX_BG           0x00000200u
#define EXT4_RO_COMPAT_SPARSE_SUPER     0x00000001u
#define EXT4_RO_COMPAT_LARGE_FILE       0x00000002u
#define EXT4_RO_COMPAT_BTREE_DIR        0x00000004u
#define EXT4_RO_COMPAT_HUGE_FILE        0x00000008u
#define EXT4_RO_COMPAT_DIR_NLINK        0x00000020u
#define EXT4_RO_COMPAT_EXTRA_ISIZE      0x00000040u
#define EXT4_RO_COMPAT_GDT_CSUM         0x00000010u
#define EXT4_RO_COMPAT_METADATA_CSUM    0x00000400u
#define EXT4_INCOMPAT_CSUM_SEED         0x00002000u

/* Offsets inside the superblock the checksum code needs. */
#define EXT4_SB_UUID_OFF      0x68u
#define EXT4_SB_CSUM_SEED_OFF 0x270u

/* Features this driver can read and write without changing on-disk layout.
 * Anything outside these masks makes the volume read-only (ro_compat) or
 * is refused outright (incompat). */
#define EXT4_INCOMPAT_KNOWN (EXT4_INCOMPAT_FILETYPE | EXT4_INCOMPAT_RECOVER | \
                             EXT4_INCOMPAT_EXTENTS | EXT4_INCOMPAT_64BIT |  \
                             EXT4_INCOMPAT_FLEX_BG | EXT4_INCOMPAT_CSUM_SEED)
#define EXT4_RO_COMPAT_KNOWN (EXT4_RO_COMPAT_SPARSE_SUPER |                  \
                              EXT4_RO_COMPAT_LARGE_FILE |                    \
                              EXT4_RO_COMPAT_BTREE_DIR |                     \
                              EXT4_RO_COMPAT_HUGE_FILE |                     \
                              EXT4_RO_COMPAT_DIR_NLINK |                     \
                              EXT4_RO_COMPAT_EXTRA_ISIZE |                   \
                              EXT4_RO_COMPAT_GDT_CSUM |                      \
                              EXT4_RO_COMPAT_METADATA_CSUM)
#define EXT4_RO_COMPAT_METADATA_CSUM    0x00000400u

/* File types in a directory entry. */
#define EXT4_FT_UNKNOWN   0u
#define EXT4_FT_REG_FILE  1u
#define EXT4_FT_DIR       2u
#define EXT4_FT_SYMLINK   7u

/* The 12-byte tail every directory block carries on a metadata_csum volume. */
#define EXT4_DIR_TAIL_SIZE 12u

/* The inode flag that says "i_block holds an extent tree". */
#define EXT4_INODE_FLAG_EXTENTS 0x00080000u

/* The magic of an extent tree header. */
#define EXT4_EXTENT_MAGIC 0xF30Au

/* ---- in-memory structures --------------------------------------------- */

/* One inode, as the driver caches it. The raw i_block array is kept so
 * the extent tree can be walked again without another inode read. */
typedef struct {
  UINT16 mode;        /* POSIX mode bits */
  UINT16 links;
  UINT32 flags;
  UINT32 blocks;      /* 512-byte units, as the format counts them */
  UINT64 size;        /* bytes */
  UINT16 extra_isize;
  UINT32 gen;         /* i_generation: part of the inode and dir checksums */
  UINT8  i_block[60]; /* extent tree root */
  /* The four classic timestamps at 0x08..0x17. They used to be left at zero,
   * so every file this driver created showed 1970-01-01 to any other OS that
   * mounted the volume, and a deleted inode kept i_dtime = 0 (see ext4_now). */
  UINT32 atime;
  UINT32 ctime;
  UINT32 mtime;
  UINT32 dtime;       /* i_dtime: set when the record is released */
  /* i_crtime at 0x90: the birth time. It is one of the extra fields that only
   * exist on a 256-byte inode whose i_extra_isize reaches it, which is why it is
   * written through the same guard inode.c uses for i_extra_isize and
   * i_size_high. Before this field existed the driver wrote nothing there, so
   * statx()/`ls --time=birth` on another OS reported no birth time at all. */
  UINT32 crtime;
} ext4_inode_t;

/* One block group. */
typedef struct {
  UINT64 block_bitmap;
  UINT64 inode_bitmap;
  UINT64 inode_table;
  UINT32 free_blocks;
  UINT32 free_inodes;
  UINT32 used_dirs;
  /* The crc32c of the flex group's bitmaps (metadata_csum). They live in the
   * descriptor that owns the bitmap - the first group of a flex group - and
   * have to travel with every descriptor write. */
  UINT32 block_bitmap_csum;
  UINT32 inode_bitmap_csum;
  /* High-water mark: inodes with an index at or past this point have never
   * been used. e2fsck refuses an inode the bitmap hands out beyond the mark
   * ("found in group N's unused inodes area"). */
  UINT32 itable_unused;
} ext4_group_t;

typedef struct {
  blkdev_t   *dev;
  UINT32      block_size;
  UINT32      block_shift;  /* log2(block_size) - 10 */
  UINT32      blocks_per_group;
  UINT32      inodes_per_group;
  UINT32      inodes_count;
  UINT64      blocks_count;
  UINT32      first_data_block;
  UINT32      desc_size;    /* 32 or 64 bytes per group descriptor */
  UINT32      group_count;
  UINT32      feature_compat;
  UINT32      feature_incompat;
  UINT32      feature_ro_compat;
  UINT32      inode_size;
  UINT32      root_ino;
  UINT32      lost_found_ino;
  UINT32      journal_ino;
  UINT32      free_blocks;
  UINT32      free_inodes;
  ext4_group_t groups[EXT4_MAX_GROUPS];
  /* metadata_csum state: the volume uuid, the seed every checksum starts
   * from, and whether the feature is on at all. Without the seed the driver
   * cannot write a single inode without breaking the volume's checksums. */
  UINT8       uuid[16];
  UINT32      csum_seed;
  UINT8       metadata_csum;
  UINT8       mounted;
  /* Set when the volume was left with a journal that still needs replaying.
   * This driver has no replayer, and writing underneath an unreplayed journal
   * is how a mount corrupts a clean-looking file system, so such a volume is
   * mounted read-only and every mutating call refuses. */
  UINT8       read_only;
} ext4_fs_t;

/* ---- API --------------------------------------------------------------- */

/* Does this device hold an ext4 volume? Reads the superblock magic only. */
int ext4_probe(blkdev_t *dev);

/* Mount a volume: superblock, group descriptors, root inode. */
int ext4_mount(ext4_fs_t *fs, blkdev_t *dev);

/* Release a mounted volume. */
void ext4_unmount(ext4_fs_t *fs);

/* Create a file system of `bytes` on the device. The size must be a
 * multiple of the block size and large enough for the metadata. */
int ext4_format(ext4_fs_t *fs, blkdev_t *dev, UINT64 bytes);

/* Inodes. */
int ext4_inode_read(ext4_fs_t *fs, UINT32 ino, ext4_inode_t *out);
int ext4_inode_write(ext4_fs_t *fs, UINT32 ino, const ext4_inode_t *in);

/* File data. Both return the number of bytes moved or -1. */
INT64 ext4_read(ext4_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len);
INT64 ext4_write(ext4_fs_t *fs, UINT32 ino, UINT64 off, const void *buf,
                 UINT32 len);

/* Directories. */
UINT32 ext4_lookup(ext4_fs_t *fs, UINT32 dir_ino, const char *name);
int    ext4_readdir(ext4_fs_t *fs, UINT32 dir_ino,
                    void (*cb)(void *arg, UINT32 ino, const char *name),
                    void *arg);
UINT32 ext4_creat(ext4_fs_t *fs, UINT32 dir_ino, const char *name);
UINT32 ext4_mkdir(ext4_fs_t *fs, UINT32 dir_ino, const char *name);
int    ext4_unlink(ext4_fs_t *fs, UINT32 dir_ino, const char *name);
/* Rename one entry, within a directory or into another one. Returns 0 on
 * success and -1 when the move is refused (a directory into its own subtree,
 * a directory replacing a name) or cannot be written. */
int    ext4_rename(ext4_fs_t *fs, UINT32 olddir, const char *oldname,
                   UINT32 newdir, const char *newname);
/* Give `ino` a second name, `name`, in `dir_ino`. Returns 0 on success and -1
 * when the format forbids it (a directory, a saturated link count), the name
 * is already taken, or the entry cannot be written. */
int    ext4_link(ext4_fs_t *fs, UINT32 ino, UINT32 dir_ino, const char *name);
/* Create a symbolic link `name` in `dir_ino`. Targets up to 60 bytes use the
 * native ext4 fast-symlink layout (inline in i_block, zero blocks); longer
 * targets are stored in data blocks. Returns 0 or -1. */
int    ext4_symlink(ext4_fs_t *fs, UINT32 dir_ino, const char *name,
                    const char *target);
/* Copy up to `cap` bytes of an ext4 symlink target into `buf`; returns the
 * copied length, or -1 when the inode is missing/not a symlink. Handles both
 * fast inline symlinks and block-backed targets. */
int    ext4_readlink(ext4_fs_t *fs, UINT32 ino, char *buf, UINT32 cap);

/* Metadata of one inode: size and the file type in the POSIX mode bits. */
int    ext4_stat(ext4_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode);

/* Write the metadata back to the volume. */
int    ext4_sync(ext4_fs_t *fs);

/* Recount the free blocks from the bitmaps, bounded by blocks_count. Used by
 * the mount path when the medium is smaller than the volume claims to be. */
int    ext4_recount_free(ext4_fs_t *fs);

/* Format a ramdisk, mount it and exercise the read/write/lookup/readdir/
 * unlink paths end to end. Returns 0 on success, -1 on failure. Runs at boot
 * as a built-in regression test. */
int    ext4_selftest(void);

/* The dispatch-layer view of a mounted ext4 volume. */
struct vfs_fs;
struct vfs_fs *ext4_vfs(ext4_fs_t *fs);
/* Fill caller-owned storage: one adapter per mounted ext4 volume. */
void ext4_vfs_init(struct vfs_fs *view, ext4_fs_t *fs);

#endif /* NOVUS_EXT4_H */
