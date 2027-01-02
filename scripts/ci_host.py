"""Run the host-only regression suite without a cross compiler or QEMU."""
from __future__ import annotations

import argparse
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

from ci_common import BUILD_ROOT, ROOT, dump_json, report
from hostbash import child_env, spawn
from hostbash import host_bash as resolve_host_bash

REQUIRED_SHELL = (
    "display-selftest.sh", "irq-selftest.sh", "dwm-selftest.sh", "blkdev-selftest.sh",
)
OPTIONAL_SHELL = (
    "boot-cfg-selftest.sh",
    "hotkey-selftest.sh",
    "notify-selftest.sh",
    "nuc-selftest.sh", "novusfs-super-selftest.sh", "novusfs-wal-recovery-selftest.sh",
    "novusfs-trim-selftest.sh",
    "novusfs-merkle-selftest.sh",
    "novusfs-bmap-tx-selftest.sh",
    "novusfs-churn-selftest.sh",
    "novusfs-crash-selftest.sh",
    "novusfs-commit-fail-selftest.sh",
    # A write that reports failure but leaves bytes behind, on a volume that
    # keeps running: every other failure model either lands the whole write or
    # none of it, and a real flash page can do neither.
    "novusfs-partial-write-selftest.sh",
    "novusfs-redo-retry-selftest.sh",
    "ext4-extent-selftest.sh", "ext4-htree-selftest.sh",
    "ext4-dir-grow-selftest.sh", "ext4-free-twice-selftest.sh",
    "ext4-blockmap-selftest.sh",
    "ext4-rmdir-selftest.sh",
    "ext4-rename-selftest.sh",
    "ext4-image-csum-selftest.sh", "ext4-format-selftest.sh",
    "ext4-clamp-selftest.sh",
    # Every inode this driver wrote carried i_atime/i_ctime/i_mtime = 0, so a
    # file Novus OS created read back as 1970-01-01 on any other OS, and a
    # released inode kept i_dtime = 0. The stamps are read straight out of the
    # image, then e2fsck judges the volume.
    "ext4-times-selftest.sh",
    # No hard links at all: vfs_ext4.c left the dispatch layer's link hook NULL,
    # so `ln`, `cp -l` and every "write a temp, link it into place" updater got
    # VFS_RENAME_NOSYS on ext4 while working on NovusFS. The link count is read
    # off the image, duplicates and directory sources must be refused, and a
    # name past EXT4_NAME_MAX must be rejected instead of clamped to 255 bytes.
    "ext4-link-selftest.sh",
    # Symbolic links on ext4: fast inline targets (<= 60 bytes in i_block)
    # and slow extent-backed targets, readlink, lookup and duplicate refusal.
    "ext4-symlink-selftest.sh",
    # The generated UI string table is binary-searched by UTF-8 bytes, so it
    # has to stay sorted and every row has to be reachable. One hand-added row
    # sat two places late, which made three English labels unfindable, and the
    # hand-rewritten lookup used a closed range over size_t: a key below the
    # first entry set hi = SIZE_MAX and read the table around index 2^63. The
    # case checks the order, every key, that below-first keys come back
    # unchanged, and the language gate in nd_lang.c.
    "lang-dict-selftest.sh",
    # The pinyin table is generated too, and nothing compared the generator
    # with its output: running the documented --gen deleted two hand-written
    # comment blocks. imegen --check now regenerates in memory and diffs, and
    # the C case asserts what nd_ime.c's two binary searches need: sorted
    # syllables, offsets that index the pool per syllable, contiguous
    # candidate runs, 1..6 candidates per syllable, BMP CJK candidates, and
    # every prefix of every syllable accepted (else the word is untypeable).
    "ime-dict-selftest.sh",
    # A progressive JPEG names the coefficient band its scan carries in Ss/Se,
    # and the decoder indexed its 64-entry zig-zag table and its per-block
    # coefficient slot with those bytes unchecked. A frame with Se=200 walked
    # 136 bytes past the table, used the byte it found there as the coefficient
    # number and stored coefficients past the end of a one-block buffer while
    # reporting success. The case builds that frame, puts a 0xAB panel behind
    # every allocation (judged on release, before the decoder frees it), and
    # keeps a legal progressive scan and a baseline frame working.
    "jpeg-sos-selftest.sh",
    # A directory block caught mid-write: the tail metadata_csum stamps on it
    # is the only thing that tells a mixture of two versions from one of them.
    "ext4-dir-torn-selftest.sh",
    # Moving a directory to another parent rewrites its ".." record in block 0.
    # The rewrite used to skip the checksum check and stamp a fresh tail onto a
    # torn block, making its broken chain look valid and reporting success. The
    # rename must preflight that block before moving either name.
    "ext4-dir-repoint-torn-selftest.sh",
    # A name laid out across block_size - 12 is cut by the checksum tail while
    # the create still reports a valid inode: the file exists but never shows up
    # in the listing. The split has to stop at room and fall through to a new
    # block instead.
    "ext4-dir-tail-selftest.sh",
    # A deleted record keeps its own rec_len, so without a fold into the record
    # in front of it the hole it leaves only takes a name of the same size and
    # every rewrite appends a block. Six 40-byte holes have to become one slot
    # that holds two 100-byte names.
    "ext4-dir-reuse-selftest.sh",
    # A three-block write whose second block never reaches the medium: the
    # block that did land is reported (short count) and owned by the inode,
    # where the extent branch used to return -1 and leave the allocation in
    # the bitmap with nothing pointing at it.
    "ext4-write-fail-selftest.sh",
    # The same failure, on a volume without the extents feature: the classic
    # block map used to publish the pointer before the data arrived, so a lost
    # data write left the map naming a block that still held the deleted
    # file's bytes - a short retry then read those bytes back.
    "ext4-blockmap-fail-selftest.sh",
    # A classic block map growing into its depth-2 tree rewrites the existing
    # leaf and then the existing root. When the root write failed and the clear
    # write of the leaf slot after it failed too, the old fail path still freed
    # the data block: the live leaf on the medium kept pointing at a block the
    # bitmap handed out again. Blocks still reachable from an uncleared slot
    # now stay allocated (leaked), and blockmap_link() returns -2 so the caller
    # does not free its block either.
    "ext4-blockmap-clear-fail-selftest.sh",
    # rename("a", "b") over an existing file used to unlink b first (dropping
    # its name, freeing its blocks and inode) and only then insert the new
    # name: a failed insert returned -1 with "a" still the source name and "b"
    # gone for good. The destination record is now repointed at the source
    # inode in place and the old inode is released only after the old name is
    # dropped; fault injection over every write of the rename must never see
    # the old name survive while the destination name vanished.
    "ext4-rename-overwrite-fail-selftest.sh",
    # ext4_write() publishes its new map with a single inode write at the end.
    # When that write is lost, the data blocks and any promoted/split leaf it
    # allocated stayed in the bitmap with nothing naming them, and after a
    # depth-1 leaf split the old leaf had already been trimmed on the medium so
    # the old inode on the medium lost every extent that moved to the fresh
    # leaf. The leaves are now snapshotted before they are rewritten and the
    # blocks the old tree does not name are returned to the bitmap after the
    # snapshots are restored; fault injection over every write of an 8-block
    # fresh write and of a one-block split append must leave size, data, map
    # and bitmap accounting in agreement.
    "ext4-write-inode-fail-selftest.sh",
    # Classic block-map write whose final inode write fails: blockmap_link()
    # already wrote pointers into existing indirect blocks (or created fresh
    # ones) while the inode on the medium still holds the old size and
    # i_blocks. Rollback snapshots those indirect blocks, restores them and
    # frees every block only the new map named; fault injection over every
    # device write of a 16-block fresh write and a 4-block append through an
    # existing single-indirect block must keep map and bitmap accounting exact.
    "ext4-write-blockmap-fail-selftest.sh",
    # A 64-bit file offset turned into a 32-bit logical block: on an extents
    # inode the cast wrapped, so ((UINT64)1 << 32) * block_size overwrote the
    # file's first block and grew i_size to 16 TiB (and the read side handed
    # block 0 back at that offset). Writes past block 2^32-1 are refused whole
    # and reads there are end of file.
    "ext4-hugeoff-selftest.sh",
    # Adding an extent to a depth-2 extent tree (inode root -> index node ->
    # leaf) used to fall into the depth-1 branch and insert an extent record
    # into the *index* node, overwriting its child pointer while reporting
    # success. The write path now descends to the leaf, updates it in place
    # when it has room, and refuses a full leaf or depth > 2 untouched.
    "ext4-extent-d2-selftest.sh",
    # Splitting a full depth-1 extent leaf used to write the trimmed old leaf
    # first and the fresh leaf second: a lost write of the fresh leaf freed it
    # and returned -1, but the old leaf had already dropped the extents meant
    # to move, so half the file read as holes with its blocks still allocated.
    # The fresh leaf is now published before the old one is trimmed, so any
    # failure leaves the tree whole and returns the fresh block to the bitmap.
    "ext4-extent-split-fail-selftest.sh",
    # ext4_inode_truncate() released all data and tree blocks into the bitmap
    # before writing the cleared inode. A failed inode-table write therefore
    # left those blocks free for reuse while the on-disk inode still pointed
    # at them (the next file overwrote its data, a retry double-freed them).
    # The inode write is now the commit point: on failure nothing is released
    # and the file is intact, checked for depth-0 and depth-1 extent trees.
    "ext4-trunc-fail-selftest.sh",
    # ext4_inode_truncate() dropped ext4_free_block()'s answer while walking the
    # extent tree: a refused release (failed bitmap write) leaked the block and
    # still returned 0. A refusal is now recorded while the walk keeps freeing
    # the rest, and truncate returns -1, for depth-0 data, a depth-1 leaf and
    # data blocks inside a depth-1 tree.
    "ext4-trunc-free-fail-selftest.sh",
    # block-map (ext2/ext3) truncate: the walk stopped at the first refused
    # release, so one bad bitmap write stranded every block after it too.
    # Refusals are recorded while the rest of the direct/indirect map is still
    # released, and truncate returns -1.
    "ext4-trunc-blockmap-free-fail-selftest.sh",
    # unlink cast the final ext4_free_inode() to void: when the inode-bitmap
    # write or its group/superblock update failed, the name was gone and the
    # blocks were back, but the inode bit stayed set (the inode number leaked)
    # while unlink returned 0. A refused inode release now logs and returns -1
    # for both a last-link file and an empty directory.
    "ext4-unlink-free-fail-selftest.sh",
    # unlink/rmdir dropped the name first, then called ext4_inode_truncate().
    # A refused inode-table clear left the name gone, the blocks and inode bit
    # still charged and (for rmdir) the parent under-linked: an unreachable
    # orphan. The parent block is now snapshotted before the drop and put back
    # with the parent accounting when truncate refuses.
    "ext4-unlink-trunc-fail-selftest.sh",
    # ... and when the inode clear DOES land but the block release is refused,
    # restoring the parent snapshot resurrected the name onto a cleared inode:
    # a zero-length file/directory with its blocks leaked, caller told -1. The
    # cleared inode on the medium now finishes the delete instead (name gone,
    # inode bit released, only the refused block leaks, -1 still reported).
    "ext4-unlink-release-fail-selftest.sh",
    # mkdir/unlink cast the parent's link-count write and the group's
    # used_dirs write to void: a failed inode-table write still returned a live
    # subdirectory with the parent under-linked, or removed a name while the
    # on-disk count still paid for it. The accounting writes are now checked
    # and claimed before the name moves, and rolled back on failure.
    "ext4-linkcount-fail-selftest.sh",
    # A directory renamed to another parent moved both names first, then
    # repointed its ".." and adjusted the two parents' link counts. A failed
    # write in that second half returned -1 with the directory already under
    # its new name and ".." still on the old parent (or the counts stale). The
    # ".." rewrite and both counts are now written before the names move and
    # rolled back on failure.
    "ext4-rename-dir-fail-selftest.sh",
    # A failed group descriptor or superblock write during block/inode alloc
    # and free was cast to void and reported success, leaving the on-disk
    # bitmap bit disagreeing with its descriptor checksum (group refused as
    # torn) and the free counters ahead. The write is checked now, the bit,
    # descriptors and counters are rolled back, and the call returns -1.
    "ext4-alloc-rollback-selftest.sh",
    # Directory growth appended a fresh block, published it in the extent
    # tree (leaf rewritten in place, promoted/split leaf) or block-map pointer
    # blocks, and only then wrote the inode with the new i_size / i_blocks.
    # When that inode write failed the call returned -1 with the new block
    # (and any fresh leaf or indirect block) still charged in the bitmap and
    # nothing on the medium describing it. The leaf/pointer blocks are now
    # snapshotted and restored and the blocks handed back.
    "ext4-dir-grow-fail-selftest.sh",
    # The read/write extent walkers trusted a node's entry count and depth as
    # read: a torn leaf claiming entries=600 was scanned past the block buffer
    # (into the neighbouring static) and read as a clean hole, and a child
    # pointing back up the tree had no depth check to stop it. Entry count,
    # depth (<=2, one less than the parent) and leaf geometry are now checked
    # before a slot is read, on the map, read and write paths alike.
    "ext4-extent-geom-selftest.sh",
    # The superblock and each group descriptor carry a crc32c on a
    # metadata_csum volume; this is the mount path checking them instead of
    # letting a half-written descriptor point the allocator at another group.
    "ext4-meta-csum-selftest.sh",
    # The same read-side rule for the two records the block map runs on: the
    # inode (size + extent root) and every extent tree node.
    "ext4-inode-csum-selftest.sh",
    # The last of the four metadata checksums: the block and inode bitmaps,
    # whose values live in the group descriptor. The bits are what the
    # allocator trusts, so a mixture of two versions hands out a block that
    # already has an owner.
    "ext4-bitmap-csum-selftest.sh",
    # The record chain itself: rec_len against name_len, on volumes that have
    # no checksum tail to lean on. An over-long name in a short record reads
    # past the block and makes the insert path subtract a bigger number from a
    # smaller one, i.e. write outside the block.
    "ext4-dirent-geom-selftest.sh",
    # sync() on a real disk is only durable after a cache flush. These two run
    # the save path against a volatile write-back cache and cut power, which is
    # the one thing a memory image cannot model.
    "ext4-durable-selftest.sh", "ntfs-durable-selftest.sh",
    # The third shape a failing device has: the write lands in part and then
    # reports failure. A bitmap block rewritten half way is a block no later
    # alloc or free in the group accepts, and an inode table block that moved
    # under a -1 contradicts "the file did not change".
    "ext4-partial-meta-selftest.sh",
    # An extent with ee_len bit 15 set is preallocated: the blocks exist but
    # their contents are undefined, and every ext4 reader must see zeros. This
    # driver masked the bit off and mapped the blocks as data, so a read handed
    # back whatever the medium still held (a freed file's contents, another
    # file's data after a resize) with no error anywhere. The read now answers
    # zeros, a write into such a run is refused by name instead of silently
    # writing bytes that no other ext4 reader would ever see, and
    # ext4_map_block() still reports the physical block so directory walks and
    # the rollback collector keep working.
    "ext4-unwritten-selftest.sh",
    "check-stage3-installer-text.sh", "install-script-selftest.sh",
    "hid-boot-selftest.sh",
    "hid-pushpop-selftest.sh", "usb-defer-selftest.sh",
    "vfs-mount-rename-selftest.sh",
    # A delete can be refused for seven different reasons that need seven
    # different actions from the user. The mount layer knew which one it was
    # all along but folded them into -1; this pins one code per reason (and
    # that the guard cases never reach the back end).
    "vfs-remove-code-selftest.sh",
    "xhci-fields-selftest.sh", "xhci-composite-selftest.sh",
    "xhci-physical-selftest.sh",
    "novu-bank-selftest.sh", "novu-queue-selftest.sh",
    "novusfs-sparse-selftest.sh",
    "novusfs-bigwrite-selftest.sh", "novusfs-bmap-alloc-selftest.sh",
    # The Merkle tree is verified by rebuilding it, so the builder can never
    # disagree with itself; this one compares the whole tree, node by node,
    # against an independent reference built from the same frozen rule.
    "novusfs-merkle-selftest.sh",
    "novusfs-bmap-tx-selftest.sh",
    "novusfs-churn-selftest.sh",
    "novusfs-namelen-selftest.sh", "novusfs-dupname-selftest.sh",
    "novusfs-rename-dup-selftest.sh",
    # These four were written early and then never registered, so they never
    # ran: fullvol and rename had been failing on the "+2 blocks of slack" in
    # write_has_room (see fs/novusfs/novusfs.c) for as long as it existed.
    "novusfs-fullvol-selftest.sh", "novusfs-rename-selftest.sh",
    "novusfs-dirscale-selftest.sh", "novusfs-mount-selftest.sh",
    "fat-name-selftest.sh", "fat-lfn-selftest.sh", "ntfs-name-selftest.sh",
    "ntfs-index-selftest.sh", "ntfs-free-selftest.sh",
    "ntfs-rename-selftest.sh", "ntfs-io-selftest.sh",
    "ntfs-size-sync-selftest.sh", "ntfs-append-selftest.sh",
    "ntfs-sparse-append-selftest.sh",
    "ntfs-sparse-hole-selftest.sh",
    # $DATA header 0x38 is the valid data length: the bytes between it and
    # data_size belong to the file but were never written, so NTFS says they
    # read as zeros. The driver only ever wrote 0x38 (always equal to
    # data_size) and never read it, so on a Windows volume with a preallocated
    # or lazily-initialized tail the read handed back the stale cluster
    # contents - a freed file's body, or another file's data - as this file's
    # bytes. Reads now stop at the valid length, a write that grows it zeroes
    # the range first, and a header that claims more initialized data than data
    # is clamped instead of trusted.
    "ntfs-vdl-selftest.sh",
    # Every NTFS record carries four times twice: $STANDARD_INFORMATION at
    # 0x00/0x08/0x10/0x18 and the unnamed $FILE_NAME at 0x08/0x10/0x18/0x20.
    # The driver wrote neither, so a file created here came out as
    # 1601-01-01T00:00:00Z on Windows and kept that as its modification date
    # forever; worse, the attribute flags were written at SI offset 0x00
    # instead of 0x20, which put 32 ticks in the creation time and left the
    # flags zero. Records are now stamped from rtc_unix() on create / write /
    # truncate, and the flags moved to 0x20 in both the record builder and the
    # formatter.
    "ntfs-time-selftest.sh",
    # The other three copies of those times: the $FILE_NAME key inside the
    # parent's $I30 entry (what a directory listing is served from) and the
    # directory's own record. Both were left at 1601-01-01 / at the moment the
    # directory was created, so a listing showed stale dates and a directory
    # never showed that anything had been created in it.
    "ntfs-dir-time-selftest.sh",
    # NTFS $DATA can name a stream whose bytes on the medium are not the file's
    # bytes: flag 0x0001 is LZNT1-compressed, 0x4000 is EFS-encrypted. The
    # driver never read the flags at all - a compressed file's runlist is an
    # ordinary runlist, so reading it returned the encoded bytes as content (a
    # copy that looked complete and was garbage), and writing or emptying it
    # rewrote a layout it cannot measure. LZNT1 is decoded now (fs/ntfs/lznt1.c
    # plus the unit walk in ntfs_data_read); EFS, and writing or truncating
    # either shape, still refuse with one capped log line naming the flag.
    # Sparse streams and resident values keep working.
    "ntfs-compressed-selftest.sh",
    # The decoder that refusal was waiting for: fs/ntfs/lznt1.c turns an
    # LZNT1 unit into file bytes, and the same case now proves a compressed
    # file reads back exactly, that a unit stored raw is not decoded, and
    # that a stream which does not decode is refused whole.
    "lznt1-selftest.sh",
    "ntfs-promote-selftest.sh", "ntfs-geometry-selftest.sh",
    "ntfs-mkdir-dot-selftest.sh",
    # SYS_STATFS answered "unknown" for every NTFS volume: the driver never set
    # vfs_fs_t::statfs, so `df` and the file manager's space line had no number
    # while a Windows machine on the same disk had one. ntfs_statfs() now counts
    # $Bitmap (NTFS keeps no free-cluster counter) and the test cross-checks it
    # against its own byte-by-byte walk of the bitmap.
    "ntfs-statfs-selftest.sh",
    # The same hole in the other two readers that can answer at all: FAT keeps
    # its free count in the allocation table's zero entries, exFAT in the
    # allocation bitmap, and neither adapter set vfs_fs_t::statfs - so every
    # ESP, USB stick and exFAT card answered "unknown" to `df` while Windows
    # answered the number at once.
    "fat-statfs-selftest.sh", "exfat-statfs-selftest.sh",
    # FAT12/16/32 and exFAT are no longer read-only VFS mounts: these drive
    # create/write/sparse/mkdir/unlink/rename/trunc through the public VFS
    # adapter, remount to verify on-disk persistence, and cover directory
    # growth plus the read-only-device refusal path.
    "fat-rw-selftest.sh", "exfat-rw-selftest.sh",
    # Rewriting a file released its old cluster chain before the new image was
    # on the medium: a rewrite that did not fit, or one device write that
    # answered -1, left the directory entry naming clusters already back on the
    # free list - silent data loss the moment anything else took that space.
    "fat-write-selftest.sh",
    # Freeing a record clears its IN_USE flag before returning its clusters:
    # the old order freed clusters first, so a failed final record write left
    # an in-use record naming clusters the bitmap had already handed out.
    "ntfs-record-free-order-selftest.sh",
    "exfat-upcase-selftest.sh", "fat-chain-selftest.sh",
    "fat-capacity-selftest.sh", "fat-debug-write-selftest.sh",
    "sched-selftest.sh", "proc-selftest.sh", "time-selftest.sh", "iso9660-selftest.sh", "mountcfg-cycle-selftest.sh",
    # A USB stick plugged in after boot must mount itself, honour the
    # medium's write-protect bit, warn on unsafe removal and stop accepting
    # writes the moment it is pulled. Exercises the real mountcfg poll loop
    # and media_event queue against a fake block layer.
    "usb-automount-selftest.sh",
    # ISO 9660 was the last back end without a statfs hook, so `df` on a
    # mounted disc - and on the live image itself - answered "unknown". The
    # size comes from the descriptor the mount used (Joliet, when present),
    # free space is 0 on closed media, and a descriptor that states no size is
    # still "unknown" rather than an empty disc.
    "iso9660-statfs-selftest.sh",
    # The GPT header carries a second checksum over the partition entry array,
    # and gpt_read() only verified the first. A flipped byte in an unused slot
    # became a partition with a random range, one in a used slot moved that
    # partition, and a header naming an array past the end of the device
    # returned the partitions that happened to fit - all as success. The
    # installer's "never overwrite a damaged table" gate reads this function,
    # so it could not see any of it.
    "gpt-selftest.sh",
    "vfs-readonly-selftest.sh", "nvme-queue-selftest.sh",
    "vfs-trunc-selftest.sh",
    "vfs-space-selftest.sh",
    "vfs-append-selftest.sh",
    # Symbolic links end-to-end through NovusFS -> VFS -> mount path layer:
    # symlink/readlink/lstat, relative/absolute/dir/chain following,
    # dangling/loop refusal, link-only rename/unlink and remount persistence.
    "vfs-symlink-selftest.sh",
    "vfs-longpath-selftest.sh",
    "vfs-dotleaf-selftest.sh",
    # The path walk handed "." and ".." to the back end as ordinary names, so
    # resolving them depended on the medium storing those records (a FAT root
    # has no "..", ISO9660 spells it 0x2A) and ".." at a mount point could not
    # leave the mounted volume at all.
    "vfs-dotpath-selftest.sh",
    "ntfs-trunc-selftest.sh",
    "ahci-cfis-selftest.sh",
    "browser-charset-selftest.sh",
    "browser-chunk-selftest.sh",
    "browser-cookie-selftest.sh",
    "browser-head-selftest.sh",
    "browser-html-selftest.sh",
    "browser-inflate-selftest.sh",
    "browser-list-selftest.sh",
    "browser-ua-selftest.sh",
    # NCOpenGL: CPU fixed-point OpenGL subset (C core + C++ wrapper).
    "ncgl-selftest.sh",
    "nvgpu-selftest.sh",
    "ncgl-cxx-selftest.sh",
    "browser-color-selftest.sh",
    "browser-css-color-selftest.sh",
    "browser-css-media-selftest.sh",
    "browser-css-var-selftest.sh",
    "browser-display-selftest.sh",
    "browser-decoration-selftest.sh",
    "browser-visibility-selftest.sh",
    "browser-class-selftest.sh",
    "browser-css-sel-selftest.sh",
    "browser-rule-selftest.sh",
    "browser-align-selftest.sh",
    "browser-break-selftest.sh",
    "browser-refresh-selftest.sh",
    "browser-tag-selftest.sh",
    "nuspy-parse-selftest.sh",
    "nuspy-exec-selftest.sh",
    "browser-url-selftest.sh",
    "browser-url-oracle-selftest.sh",
    "shell-glob-selftest.sh",
    "tz-selftest.sh",
    "net-tcp-selftest.sh",
    "dns-selftest.sh",
    # The DHCP client: BROADCAST flag while unconfigured, pad-only option
    # walker, lease renewal at T1/T2 and DHCPNAK handling.
    "dhcp-selftest.sh",
    # The ARP cache: requests aimed at us are answered, a mapping ages from
    # the last packet that taught it instead of the last lookup, and only
    # packets addressed to this host are allowed into the cache.
    "arp-selftest.sh",
    # UDP datagrams: the checksum is verified on the way in, the header length
    # decides how many bytes a parser sees, and what we send carries a real
    # checksum instead of "not computed".
    "udp-selftest.sh",
    # Generic SYS_NETPROTO TCP/UDP request-reply exchange loop: handshake,
    # transmit, bounded receive, idle completion and invalid-request guards.
    "net-proto-selftest.sh",
    # Built-in FTP server loopback test: banner/login, PASV, RETR, STOR,
    # LIST, path commands, rename/delete and QUIT over the real server code.
    "ftp-srv-selftest.sh",
    # Built-in SMB2/SMB 2.1 server loopback test: dialect 2.1/2.0.2 negotiate,
    # anonymous + NTLMSSP/SPNEGO guest session setup, tree connect, create,
    # read/write/flush/close, query info/directory pagination and glob, echo,
    # tree disconnect, logoff and restart over the real server code.
    "smb-srv-selftest.sh",
    # NE2000/DP8390 PCI and RTL8168/8111/8169 network driver host regression:
    # register/ring programming, MAC PROM read, remote-DMA TX/RX, ring wrap,
    # error accounting, descriptor ownership and link polling.
    "eth-driver-selftest.sh",
    # Phone package generator (tools/phonekit): Android boot image v0/v2,
    # fastboot/recovery ZIP layout, huawei/oppo/generic profile guards,
    # checksum verification and simulated fastboot/recovery installs.
    "phonekit-selftest.sh",
    # IPv4 fragments: a datagram split by the path MTU is reassembled (in any
    # order, with the byte count as the completion test) instead of having its
    # tail dropped and its head handed up as a whole datagram whose transport
    # checksum could not match. Overlaps discard the datagram (RFC 5722), a
    # ragged non-last piece is refused, and a lost tail expires after 3 s.
    "net-frag-selftest.sh",
    # SNTP: the reply must come from UDP/123, not merely from the right host,
    # and a machine whose wall clock reads zero (no RTC, unreadable CMOS) still
    # sends the request and is set from the server's transmit time plus half
    # the round trip instead of never learning the time at all.
    "net-ntp-selftest.sh",
    "p256-ecdh-selftest.sh",
    "tls12-record-selftest.sh",
    "nd-liquid-selftest.sh",
    "imgview-fit-selftest.sh",
    "imgview-orient-selftest.sh",
    "imgview-gif-selftest.sh",
    "imgview-media-selftest.sh",
    "openwith-selftest.sh",
    "pdf-selftest.sh",
    "pathbar-selftest.sh",
    "listview-selftest.sh",
    "explorer-selftest.sh",
    "browser-input-fuzz.sh",
    "clip-selftest.sh",
    "fsmsg-selftest.sh",
    # shell 的路径折叠（apps/src/shell/path.rs）：`~` 与 `~name` 的区别、
    # 反复 `..` 不越过根、输出缓冲不够时拒绝而不是给前缀。
    "shell-path-selftest.sh",
    # nsh 的顶层行切分（apps/src/shell/scan.rs）：引号、反斜杠转义与
    # `$( ... )` 是一整个不可拆的单元，`;` `|` `&` 写在其内不切行；
    # `$( ... )` 的配对括号对引号与转义同样免疫。
    "shell-scan-selftest.sh",
    # nsh 端到端（apps/src/shell + fs.rs/ipc.rs/tzfmt.rs 真实代码 + 内存 VFS
    # 桩）：把整行命令喂给 Shell::run_line，核对内建命令、重定向、管道、
    # grep、env 的输出与退出码。
    "shell-exec-selftest.sh",
    "launcher-shortcut-selftest.sh",
    # The on-disk DLL loader shares kernel/pe_exports.c with the kernel; the
    # host case drives the export-directory walk with a synthetic image and a
    # bounds-checking fetch callback: by name, by ordinal, forwarder strings,
    # zero slots, and truncated/count-overflow/huge-index tables that must all
    # fail closed as BAD rather than read past the array.
    "pe-exports-selftest.sh",
    # ARM64 port shared layers (Desktop terminal + Server console command
    # engine, framebuffer drawing and 5x7 text) run natively on the host.
    "arm64-port-selftest.sh",
    # Built-in archive readers: ZIP, tar/tar.gz, 7z LZMA2, RAR4/RAR5.
    "archive-selftest.sh",
    # Self-hosted service manager: start/stop/restart/autostart persistence.
    "service-mgr-selftest.sh",
    # Multi-monitor topology state: mode lists, clone/extend canvas, relative
    # and free layout, overlap rejection, primary switching.
    "multimon-selftest.sh",
)
REQUIRED_PYTHON = (
    "ci_smoke_test.py", "qemu_smoke_test.py", "novusimg_test.py",
    "check_rootfs_iso_system_test.py", "check_rootfs_iso_boot_type_test.py",
)


def host_bash() -> str:
    """The bash the shell cases are run with.

    A bare "bash" is not enough on Windows: the name is also an App Execution
    alias that starts WSL, and a machine without a distro gets a stub that
    exits 1 before it runs anything. Resolving the real interpreter from PATH
    (MSYS bash here) keeps every case from "failing" for the launcher's sake.

    The resolution itself lives in scripts/hostbash.py, because System32 can
    come first on PATH and then `shutil.which("bash")` answers with the
    launcher: the suite run from PowerShell hit exactly that.
    """
    return resolve_host_bash()


def suite(root: Path) -> list[tuple[str, list[str]]]:
    scripts = root / "scripts"
    missing = [name for name in REQUIRED_SHELL + REQUIRED_PYTHON
               if not (scripts / name).is_file()]
    if missing:
        raise RuntimeError("missing required host tests: " + ", ".join(missing))
    names = REQUIRED_SHELL + tuple(name for name in OPTIONAL_SHELL
                                   if (scripts / name).is_file())
    bash = host_bash()
    return [(name, [bash, f"scripts/{name}"]) for name in names] + [
        ("python-unittest", [sys.executable, "-m", "unittest", "discover",
                             "-s", "scripts", "-p", "*_test.py"]),
    ]


def run_case(name: str, command: list[str], root: Path, output: Path,
             timeout: int) -> dict:
    started = time.monotonic()
    log = output / f"{name}.log"
    # child_env() puts the resolved bash's directory first, so a case that
    # shells out to "bash" itself (several do) gets the same interpreter
    # instead of the WSL launcher System32 offers.
    env = child_env()
    env["QEMU"] = "0"
    status, returncode, reason = "fail", None, ""
    argv, cwd = spawn(root, command)
    with log.open("wb") as stream:
        try:
            with subprocess.Popen(argv, cwd=cwd, env=env, stdout=stream,
                                  stderr=subprocess.STDOUT,
                                  stdin=subprocess.DEVNULL,
                                  start_new_session=(os.name == "posix")) as proc:
                try:
                    returncode = proc.wait(timeout=timeout)
                    status = "pass" if returncode == 0 else "fail"
                except subprocess.TimeoutExpired:
                    if os.name == "posix":
                        try:
                            os.killpg(proc.pid, signal.SIGKILL)
                        except ProcessLookupError:
                            pass
                    else:
                        # MSYS bash emulates fork with a child process that
                        # keeps the same command line; kill the whole tree so
                        # no spinning child is left behind after a timeout.
                        subprocess.run(
                            ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                            stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                        )
                        try:
                            proc.kill()
                        except OSError:
                            pass
                    returncode = proc.wait()
                    status, reason = "timeout", f"exceeded {timeout}s"
        except OSError as exc:
            reason = str(exc)
            stream.write((reason + "\n").encode("utf-8", errors="replace"))
    if status == "fail" and not reason:
        reason = f"exit {returncode}"
    return {"name": name, "command": command, "status": status,
            "returncode": returncode, "duration_s": round(time.monotonic() - started, 3),
            "reason": reason, "log": log.name}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=int, default=120, help="seconds per test group")
    parser.add_argument("--output", type=Path, default=ROOT / "out" / "ci" / "host")
    args = parser.parse_args(argv)
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    results = []
    error = ""
    try:
        commands = suite(ROOT)
    except RuntimeError as exc:
        error = str(exc)
        report(False, "host-suite", error)
    else:
        for name, command in commands:
            result = run_case(name, command, BUILD_ROOT, output, args.timeout)
            results.append(result)
            report(result["status"] == "pass", name,
                   f'{result["duration_s"]}s {result["reason"]} [{result["log"]}]')
    ok = not error and bool(results) and all(r["status"] == "pass" for r in results)
    dump_json(output / "report.json", {"ok": ok, "error": error, "results": results})
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())


