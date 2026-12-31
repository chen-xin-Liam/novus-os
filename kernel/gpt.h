/**
 * Novus OS - GUID Partition Table reader (M3).
 *
 * The live image and an installed system are both GPT disks:
 *
 *   - an EFI system partition (FAT32) that the firmware boots from and
 *     that holds the system files and signed kernel modules;
 *   - a Novus system partition carrying the NovusFS image the A core
 *     verifies with the Merkle tree (README 2.2, 4.2.2).
 *
 * Only the primary header and its entry array are read. A disk with no
 * valid GPT is reported as such and the caller decides what to do - a
 * raw disk may still hold an MBR or a filesystem. Installers must use
 * gpt_install_target() before offering a disk for destructive writes.
 *
 * The table itself counts in the disk's own blocks - that is what is
 * written in it and what every other OS reads out of it. blkdev counts in
 * 512-byte sectors. On the usual 512-byte disk the two are the same
 * number; on a 4Kn NVMe namespace one is eight times the other, so this
 * reader converts on the way in and out rather than assuming they match.
 */

#ifndef NOVUS_GPT_H
#define NOVUS_GPT_H

#include "novus/block.h"

/* Header signature "EFI PART" at LBA 1. */
#define GPT_SIGNATURE        "EFI PART"
#define GPT_SIGNATURE_LEN    8u
#define GPT_HEADER_LBA       1u
#define GPT_HEADER_MIN_SIZE  92u
#define GPT_ENTRY_SIZE       128u

/* Upper bound on entries this reader keeps. A standard GPT reserves
 * 128; Novus creates two partitions, so a small fixed table is enough
 * and keeps the parser allocation-free. */
#define GPT_MAX_PARTITIONS   16

/* Partition type GUIDs, stored in the GPT on-disk byte order (Data1
 * little-endian, then Data2, Data3, then Data4 in sequence).
 *
 * ESP:     C12A7328-F81F-11D2-BA4B-00A0C93EC93B (UEFI specification).
 * NovusFS: 4E565346-4653-4E4F-5655-534600000001, allocated for the
 *          Novus system partition. It is part of the frozen on-disk
 *          format: changing it abandons every installed system. */
#define GPT_TYPE_ESP_BYTES                                              \
  { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,                    \
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }

#define GPT_TYPE_NOVUSFS_BYTES                                          \
  { 0x46, 0x53, 0x56, 0x4E, 0x53, 0x46, 0x4F, 0x4E,                    \
    0x56, 0x55, 0x53, 0x46, 0x53, 0x00, 0x00, 0x01 }

/* Microsoft basic data partition (EBD0A0A2-B9E5-4433-87C0-68B6B72699C7),
 * what Windows calls an NTFS volume. */
#define GPT_TYPE_NTFS_BYTES                                             \
  { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,                    \
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 }

/* A partition as the table on disk describes it. `*_lba` are the values
 * straight out of the entry - counted in the disk's own blocks, which on
 * a 4Kn disk are 4096 bytes - and `first_sector` / `sector_count` are the
 * same range expressed in the 512-byte sectors the block layer counts in.
 * Keeping both is the point: the LBA is what goes back into a table that
 * is written, the sector is what blkdev_read() wants, and mixing the two
 * up is invisible on a 512-byte disk and silently wrong on a 4Kn one. */
typedef struct {
  UINT8  type_guid[16];
  UINT64 first_lba;    /* first block of the partition, in disk blocks */
  UINT64 last_lba;     /* last block, inclusive, in disk blocks */
  UINT64 first_sector; /* first_lba in 512-byte sectors */
  UINT64 sector_count; /* last_lba - first_lba + 1, in 512-byte sectors */
  CHAR16 name[36];     /* UTF-16 name, not NUL-terminated if 36 chars */
} gpt_part_t;

typedef struct {
  UINT64     sector_count;    /* whole device */
  UINT64     first_usable_lba;
  UINT64     last_usable_lba;
  UINTN      count;           /* entries stored in part[] */
  gpt_part_t part[GPT_MAX_PARTITIONS];
} gpt_table_t;

/* Read and validate the GPT on `dev`.
 *
 * Checks the header signature, revision, header size and header CRC-32
 * (computed with the CRC field zeroed, per the UEFI specification), then
 * walks the entry array and keeps every used entry up to
 * GPT_MAX_PARTITIONS. Returns 0 on success, GPT_E_NO_TABLE when the device
 * carries no GPT at all, and GPT_E_DAMAGED when it does carry one but the
 * table cannot be trusted.
 *
 * The caller that only asks "is there a usable table" can test != 0. The
 * caller that decides whether a disk may be wiped must not conflate the
 * two: a blank disk is a legitimate install target, a disk whose header
 * CRC does not match is somebody's partition table with a damaged sector,
 * and overwriting it destroys their data. */
#define GPT_E_NO_TABLE (-1)
#define GPT_E_DAMAGED  (-2)
int gpt_read(blkdev_t *dev, gpt_table_t *out);

/* A missing primary header alone is never evidence of a blank disk.
 * Only an interactive installer may offer a previous ESP + NovusFS pair. */
int gpt_install_target(blkdev_t *dev, int allow_reinstall);

/* Copy the first partition of type `type_guid` into `out`.
 * Returns 0 on success, -1 when no such partition is present. */
int gpt_find_type(const gpt_table_t *table, const UINT8 type_guid[16],
                  gpt_part_t *out);

/* Convenience wrappers for the two types Novus cares about. */
int gpt_find_esp(const gpt_table_t *table, gpt_part_t *out);
int gpt_find_novusfs(const gpt_table_t *table, gpt_part_t *out);

/* ------------------------------------------------------------------ */
/* Writing                                                             */
/* ------------------------------------------------------------------ */
/* A partition to create, as the installer describes it. The unique GUID
 * is filled in by gpt_write(), which derives it from the type GUID and
 * the slot index: a disk that has been re-imaged twice must not confuse
 * a consumer that cached the previous GUIDs. */

#define GPT_ENTRY_ARRAY_ENTRIES 128u
#define GPT_ENTRY_ARRAY_SECTORS                                           \
  ((GPT_ENTRY_ARRAY_ENTRIES * GPT_ENTRY_SIZE) / BLKDEV_SECTOR_SIZE)

typedef struct {
  UINT8  type_guid[16];
  UINT64 first_lba; /* input in 512-byte sectors, unlike gpt_part_t */
  UINT64 last_lba;  /* inclusive, also in sectors */
  CHAR16 name[36];
} gpt_part_spec_t;

/* Write a complete GPT: protective MBR, primary header, primary entry
 * array, backup entry array and backup header. Everything else on the
 * device is left alone, so the caller writes the partition payloads
 * afterwards.
 *
 * Returns 0 on success, -1 if the device is too small, a sector write
 * fails, or a partition range does not fit. */
int gpt_write(blkdev_t *dev, const gpt_part_spec_t *specs, UINTN count);

#endif /* NOVUS_GPT_H */
