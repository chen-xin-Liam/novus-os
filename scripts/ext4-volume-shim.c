/**
 * Novus OS - host shim for the ext4 inode/directory tests.
 *
 * The directory and inode code keeps the volume's free counters and bitmap
 * checksums in step through three entry points that live in volume.c and
 * alloc.c: ext4_group_update(), ext4_sb_store() and ext4_bitmap_buffer().
 * Those objects also implement ext4_blk_read()/ext4_blk_write(), which the
 * tests replace with an in-memory image, so linking them would collide.
 *
 * This shim is the volume layer with "nothing to write back": the group
 * descriptor update succeeds and the superblock store is a no-op, which is
 * exactly the state a test that assembles a descriptor by hand starts from.
 * The bitmap buffer is a plain page so that the allocation helpers have
 * somewhere to work if a test path reaches them.
 */

#include "kernel.h"
#include "ext4.h"
#include "ext4_int.h"

static UINT8 g_host_bitmap[8192];

UINT8 *ext4_bitmap_buffer(void) {
  return g_host_bitmap;
}

int ext4_sb_store(ext4_fs_t *fs) {
  (void)fs;
  return 0;
}

int ext4_group_update(ext4_fs_t *fs, UINT32 g) {
  (void)fs;
  (void)g;
  return 0;
}
