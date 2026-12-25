/**
 * Novus OS - fixture helpers for tests that turn metadata_csum on by hand.
 *
 * The driver's own formatter writes an ext2/ext3-shaped superblock with none
 * of the checksummed features, because that is what its own mount path
 * expects. A test that needs a *checked* volume - one whose superblock and
 * group descriptors carry the crc32c a mkfs.ext4 volume has had by default
 * since 2012 - therefore has to flip the feature bit itself and then stamp
 * the checksums the driver is about to verify.
 *
 * That is exactly what mkfs.ext4 does at the end of a format, and it is done
 * here with the driver's own crc32c and field layouts (fs/ext4/csum.c,
 * ext4_le.h) so a fixture can never disagree with the reader about what the
 * checksum covers.
 *
 * Both functions work on a raw medium image; the test owns the buffer.
 */

#ifndef NOVUS_SCRIPTS_EXT4_CSUM_FIXTURE_H
#define NOVUS_SCRIPTS_EXT4_CSUM_FIXTURE_H

#include "ext4.h"
#include "ext4_int.h"
#include "ext4_le.h"

/* Offset of the superblock inside the volume, and the bytes its checksum
 * covers: everything up to the 4-byte field itself. */
#define FIX_SB_OFF   1024u
#define FIX_SB_COVER 0x3FCu

/* Turn the metadata_csum bit on in s_feature_ro_compat (offset 0x64). */
static void fixture_enable_metadata_csum(UINT8 *medium) {
  UINT8 *sb = medium + FIX_SB_OFF;
  UINT32 ro = ext4_rd32(sb + 0x64);

  ext4_wr32(sb + 0x64, ro | EXT4_RO_COMPAT_METADATA_CSUM);
}

/* Stamp the superblock checksum of a volume whose feature bit is already on. */
static void fixture_stamp_sb(UINT8 *medium) {
  UINT8 *sb = medium + FIX_SB_OFF;

  ext4_wr32(sb + FIX_SB_COVER,
            ext4_crc32c(0xFFFFFFFFu, sb, FIX_SB_COVER));
}

/* Number of block groups a volume's superblock describes. */
static UINT32 fixture_groups(const UINT8 *sb) {
  UINT64 blocks = ext4_rd32(sb + 0x04);
  UINT32 first = ext4_rd32(sb + 0x14);
  UINT32 bpg = ext4_rd32(sb + 0x20);

  if ((ext4_rd32(sb + 0x60) & EXT4_INCOMPAT_64BIT) != 0u) {
    blocks |= (UINT64)ext4_rd32(sb + 0x164) << 32;
  }
  if (bpg == 0u || blocks <= (UINT64)first) {
    return 0u;
  }
  return (UINT32)((blocks - (UINT64)first + (UINT64)bpg - 1u) / (UINT64)bpg);
}

/* Stamp every group descriptor's checksum in the descriptor table. Returns 0
 * on success, -1 when the table does not fit one block of the volume (the
 * fixtures are small volumes; a multi-block table would need a loop the
 * tests never reach). */
static int fixture_stamp_gdt(UINT8 *medium) {
  const UINT8 *sb = medium + FIX_SB_OFF;
  UINT32       bs = 1024u << ext4_rd32(sb + 0x18);
  UINT32       first = ext4_rd32(sb + 0x14);
  UINT32       dsz = ext4_rd16(sb + 0xFE);
  UINT32       groups = fixture_groups(sb);
  UINT32       seed = ext4_crc32c(0xFFFFFFFFu, sb + EXT4_SB_UUID_OFF, 16u);
  UINT8       *gdt;
  UINT32       g;

  if (dsz == 0u) {
    dsz = 32u;
  }
  if (groups == 0u || groups * dsz > bs) {
    return -1;
  }
  gdt = medium + ((UINT64)first + 1u) * bs;
  for (g = 0u; g < groups; g++) {
    UINT8 *d = gdt + (UINT64)g * dsz;
    UINT8  grp[4];
    UINT32 c;

    d[0x1EU] = 0u;
    d[0x1FU] = 0u;
    ext4_wr32(grp, g);
    c = ext4_crc32c(seed, grp, 4u);
    c = ext4_crc32c(c, d, dsz);
    ext4_wr16(d + 0x1EU, (UINT16)(c & 0xFFFFu));
  }
  return 0;
}

/* Turn the feature on and make the volume self-consistent: superblock
 * checksum first, then the descriptors it points at. Returns 0 on success. */
static int fixture_stamp_volume(UINT8 *medium) {
  fixture_enable_metadata_csum(medium);
  if (fixture_stamp_gdt(medium) != 0) {
    return -1;
  }
  fixture_stamp_sb(medium);
  return 0;
}

#endif /* NOVUS_SCRIPTS_EXT4_CSUM_FIXTURE_H */
